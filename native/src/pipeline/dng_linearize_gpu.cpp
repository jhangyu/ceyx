#include "dng_linearize_gpu.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

#include <dng_host.h>
#include <dng_image.h>
#include <dng_linearization_info.h>
#include <dng_memory.h>
#include <dng_pixel_buffer.h>
#include <dng_tag_types.h>

#include "HalideBuffer.h"
#include "dng_halide_device.h"
#include "dng_linearize_f32_interleaved.h"
#include "dng_linearize_f32_mosaic.h"
#include "dng_linearize_u16_interleaved.h"
#include "dng_linearize_u16_mosaic.h"
#include "dng_linearize_u32_interleaved.h"
#include "dng_linearize_u32_mosaic.h"
#include "dng_pixel_range.h"
#include "raw_persistent_device_arena.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {

constexpr int kScaleTableEntries = 0x10000;
// Plane counts the linearize kernels are built for (generator layouts).
constexpr uint32_t kMosaicPlanes = 1;
constexpr uint32_t kInterleavedPlanes = 3;
// The SDK's folded 16-bit table holds output values; its int32 tables hold
// values scaled by 65535 * 256. T16 << 8 puts a folded value on the int32
// scale: (T16 * 256 + 128) >> 8 == T16 in the kernel's integer formula.
constexpr int kFixedPointFractionBits = 8;
// dng_image::PixelRange() of a ttFloat image (dng_image.cpp:172-201).
constexpr uint32_t kFloatImagePixelRange = 0;

void printRect(const char *name, const dng_rect &rect) {
  std::fprintf(stderr, "%s (t=%d,l=%d,b=%d,r=%d)", name, static_cast<int>(rect.t),
               static_cast<int>(rect.l), static_cast<int>(rect.b), static_cast<int>(rect.r));
}

// Storage of a Stage 1 pixel type on the device; false for a type the SDK's
// Linearize does not accept.
bool seedStorage(uint32_t pixel_type, DngStorageType &storage) {
  switch (pixel_type) {
    case ttByte:
    case ttShort:
      storage = DngStorageType::kUint16;
      return true;
    case ttLong:
      storage = DngStorageType::kUint32;
      return true;
    case ttFloat:
      storage = DngStorageType::kFloat32;
      return true;
    default:
      return false;
  }
}

// The common row count of a per-plane table (0 = absent on that plane; the
// SDK drops all-zero tables and collapses constant black per plane, the
// other planes keep the shared size). Returns false when two planes disagree.
bool commonRows(const uint32_t *rows, uint32_t planes, uint32_t &common) {
  common = 0;
  for (uint32_t plane = 0; plane < planes; ++plane) {
    if (rows[plane] == 0) continue;
    if (common != 0 && rows[plane] != common) return false;
    common = rows[plane];
  }
  return true;
}

// A zero-filled kernel table of `entries` elements of T per plane: 1-D for
// one plane, else [entries, planes] (one row of entries per plane). Zero is
// +0.0f for real32: y - (+0.0f) == y.
template <typename T>
std::shared_ptr<Buffer<void>> makeTable(int entries, uint32_t planes) {
  auto table = planes == kMosaicPlanes
                   ? std::make_shared<Buffer<void>>(halide_type_of<T>(), entries)
                   : std::make_shared<Buffer<void>>(halide_type_of<T>(), entries,
                                                    static_cast<int>(planes));
  table->template as<T>().fill(T(0));
  return table;
}

// Plane `plane`'s first element of a makeTable table.
template <typename T>
T *planeData(Buffer<void> &table, uint32_t plane) {
  return table.template as<T>().data() + static_cast<size_t>(plane) * table.dim(0).extent();
}

// Copies `entries` SDK table values into plane `plane` of `table`.
template <typename T>
void putPlane(Buffer<void> &table, uint32_t plane, const T *values, uint32_t entries) {
  std::memcpy(planeData<T>(table, plane), values, entries * sizeof(T));
}

bool uploadAndHold(const std::shared_ptr<Buffer<void>> &table, DngDeviceOpcodeChain &chain) {
  table->set_host_dirty();
  const int rc = table->copy_to_device(dng_halide_gpu_device_interface());
  if (rc != 0) {
    std::fprintf(stderr, "[Linearize] table upload failed: Halide rc=%d (expected 0)\n", rc);
    return false;
  }
  chain.hold(table);
  return true;
}

}  // namespace

bool dng_stage2_seed_upload(const dng_image &stage1, DeviceStage2 &stage2) {
  const dng_rect bounds = stage1.Bounds();
  const uint32_t pixel_type = stage1.PixelType();
  DngStorageType storage;
  if (!seedStorage(pixel_type, storage)) {
    std::fprintf(stderr,
                 "[Linearize] Stage 1 seed: expected pixel type ttByte, ttShort, ttLong or "
                 "ttFloat (%u, %u, %u, %u), got %u\n",
                 static_cast<unsigned>(ttByte), static_cast<unsigned>(ttShort),
                 static_cast<unsigned>(ttLong), static_cast<unsigned>(ttFloat),
                 static_cast<unsigned>(pixel_type));
    return false;
  }
  const uint32_t planes = stage1.Planes();
  if (bounds.IsEmpty() || planes == 0) {
    std::fprintf(stderr, "[Linearize] Stage 1 seed: expected a non-empty image, got ");
    printRect("bounds", bounds);
    std::fprintf(stderr, " with %u planes\n", static_cast<unsigned>(planes));
    return false;
  }
  const int width = static_cast<int>(bounds.W());
  const int height = static_cast<int>(bounds.H());
  const size_t row_elements = static_cast<size_t>(width) * planes;
  // The tile stays acquired until upload() has read it (no-arena path).
  const dng_const_tile_buffer tile(stage1, bounds);
  if (tile.fPlanes != planes || tile.fColStep != static_cast<int32>(planes) ||
      tile.fPlaneStep != 1 || tile.fRowStep < static_cast<int32>(row_elements)) {
    std::fprintf(stderr,
                 "[Linearize] Stage 1 seed: expected interleaved rows (col step %u, plane step 1, "
                 "row step >= %zu), got col step %d, plane step %d, row step %d\n",
                 static_cast<unsigned>(planes), row_elements, static_cast<int>(tile.fColStep),
                 static_cast<int>(tile.fPlaneStep), static_cast<int>(tile.fRowStep));
    return false;
  }
  const void *data = tile.ConstPixel(bounds.t, bounds.l, 0);
  const int dimensions = planes == kMosaicPlanes ? 2 : 3;
  ceyx::RawPersistentDeviceArena *arena = ceyx::raw_persistent_device_arena_for_current_lane();
  if (pixel_type == ttByte) {
    const halide_dimension_t shape[3] = {{0, width, static_cast<int32_t>(planes), 0},
                                         {0, height, static_cast<int32_t>(row_elements), 0},
                                         {0, static_cast<int32_t>(planes), 1, 0}};
    stage2.seed.stage_widened(arena, static_cast<const uint8_t *>(data),
                              static_cast<size_t>(tile.fRowStep), row_elements,
                              static_cast<uint32_t>(height), dimensions, shape);
  } else {
    const size_t element_bytes = dng_opcode_gpu_storage_bytes(storage);
    const halide_type_t type = storage == DngStorageType::kUint16   ? halide_type_of<uint16_t>()
                               : storage == DngStorageType::kUint32 ? halide_type_of<uint32_t>()
                                                                    : halide_type_of<float>();
    const halide_dimension_t shape[3] = {{0, width, static_cast<int32_t>(planes), 0},
                                         {0, height, tile.fRowStep, 0},
                                         {0, static_cast<int32_t>(planes), 1, 0}};
    const size_t row_stride_bytes = static_cast<size_t>(tile.fRowStep) * element_bytes;
    const size_t pixel_bytes =
        row_stride_bytes * static_cast<size_t>(height - 1) + row_elements * element_bytes;
    stage2.seed.stage(arena, data, row_stride_bytes, static_cast<uint32_t>(height), dimensions,
                      shape, pixel_bytes, type);
  }
  const int rc = stage2.seed.upload();
  if (rc != 0) {
    std::fprintf(stderr,
                 "[Linearize] Stage 1 seed upload of %dx%dx%u (pixel type %u) failed: Halide "
                 "rc=%d (expected 0)\n",
                 width, height, static_cast<unsigned>(planes), static_cast<unsigned>(pixel_type),
                 rc);
    return false;
  }
  stage2.seed_image = DngDeviceImage{stage2.seed.kernel_buffer().raw_buffer(), bounds, planes,
                                     storage, stage1.PixelRange(), pixel_type};
  stage2.chain.replace(stage2.seed_image);
  return true;
}

bool dng_linearize_gpu_apply(dng_host &host, const dng_linearization_info &info,
                             DngDeviceOpcodeChain &chain) {
  const DngDeviceImage source = chain.current();
  const dng_rect active = info.fActiveArea;
  const uint32_t src_type = source.source_pixel_type;
  DngStorageType expected_storage;
  if (!seedStorage(src_type, expected_storage) || source.storage_type != expected_storage) {
    std::fprintf(stderr,
                 "[Linearize] source pixel type %u with storage type %u: expected ttByte/ttShort "
                 "in uint16, ttLong in uint32 or ttFloat in float32 storage\n",
                 static_cast<unsigned>(src_type), static_cast<unsigned>(source.storage_type));
    return false;
  }
  const uint32_t planes = source.planes;
  if (planes != kMosaicPlanes && planes != kInterleavedPlanes) {
    std::fprintf(stderr, "[Linearize] expected %u or %u planes, got %u\n",
                 static_cast<unsigned>(kMosaicPlanes), static_cast<unsigned>(kInterleavedPlanes),
                 static_cast<unsigned>(planes));
    return false;
  }
  const bool mosaic = planes == kMosaicPlanes;
  // The SDK's Stage 2 pixel type (dng_negative.cpp DoBuildStage2).
  const bool float_output = src_type == ttLong || src_type == ttFloat;
  const uint32_t dst_type = float_output ? ttFloat : ttShort;

  // The SDK builds every plane's tables before it reads a pixel (dng_linearize_image
  // constructor), so its table errors (bad white level, int32 overflow of an 8-bit
  // source's scale table) come before the active-area check below, as in the SDK.
  dng_linearize_tables tables[kInterleavedPlanes];
  uint32_t rows_1d[kInterleavedPlanes] = {}, rows_2d[kInterleavedPlanes] = {},
           cols_2d[kInterleavedPlanes] = {};
  for (uint32_t plane = 0; plane < planes; ++plane) {
    info.BuildLinearizeTables(host, src_type, dst_type, plane, tables[plane]);
    rows_1d[plane] = tables[plane].fBlack_1D_rows;
    rows_2d[plane] = tables[plane].fBlack_2D_rows;
    cols_2d[plane] = tables[plane].fBlack_2D_cols;
  }
  if (active.IsEmpty() || (active & source.bounds) != active) {
    std::fprintf(stderr, "[Linearize] expected the active area inside the image after OpcodeList1: ");
    printRect("active area", active);
    std::fprintf(stderr, ", ");
    printRect("image bounds", source.bounds);
    std::fprintf(stderr, "\n");
    return false;
  }
  uint32_t black_rows = 0, pattern_rows = 0, pattern_cols = 0;
  if (!commonRows(rows_1d, planes, black_rows) || !commonRows(rows_2d, planes, pattern_rows) ||
      !commonRows(cols_2d, planes, pattern_cols)) {
    std::fprintf(stderr,
                 "[Linearize] expected one black table size for every plane, got 1D rows "
                 "%u/%u/%u, 2D %ux%u/%ux%u/%ux%u\n",
                 rows_1d[0], rows_1d[1], rows_1d[2], rows_2d[0], cols_2d[0], rows_2d[1],
                 cols_2d[1], rows_2d[2], cols_2d[2]);
    return false;
  }
  // Absent tables are one zero entry (the kernel indexes them modulo 1).
  black_rows = black_rows == 0 ? 1 : black_rows;
  pattern_rows = pattern_rows == 0 ? 1 : pattern_rows;
  pattern_cols = pattern_cols == 0 ? 1 : pattern_cols;
  const int pattern_entries = static_cast<int>(pattern_rows * pattern_cols);

  std::shared_ptr<Buffer<void>> rows_table, pattern_table, scale_table;
  float scale_scalar = 0.0f;
  if (float_output) {
    rows_table = makeTable<float>(static_cast<int>(black_rows), planes);
    pattern_table = makeTable<float>(pattern_entries, planes);
    if (!mosaic) scale_table = makeTable<float>(static_cast<int>(planes), kMosaicPlanes);
    for (uint32_t plane = 0; plane < planes; ++plane) {
      const dng_linearize_tables &t = tables[plane];
      if (t.fBlack_1D_rows != 0) {
        putPlane(*rows_table, plane, t.fBlack_1D_buffer->Buffer_real32(), t.fBlack_1D_rows);
      }
      if (t.fBlack_2D_rows != 0) {
        putPlane(*pattern_table, plane, t.fBlack_2D_buffer->Buffer_real32(),
                 t.fBlack_2D_rows * t.fBlack_2D_cols);
      }
      if (scale_table) planeData<float>(*scale_table, 0)[plane] = t.fScale;
    }
    scale_scalar = tables[0].fScale;
  } else {
    rows_table = makeTable<int32_t>(static_cast<int>(black_rows), planes);
    pattern_table = makeTable<int32_t>(pattern_entries, planes);
    scale_table = makeTable<int32_t>(kScaleTableEntries, planes);
    for (uint32_t plane = 0; plane < planes; ++plane) {
      const dng_linearize_tables &t = tables[plane];
      int32_t *scale = planeData<int32_t>(*scale_table, plane);
      if (t.fBlack_1D_rows == 0 && t.fBlack_2D_rows == 0) {
        // The SDK's single 16-bit table (single LUT case or constant-black collapse).
        const uint16_t *folded = t.fScale_buffer->Buffer_uint16();
        for (int i = 0; i < kScaleTableEntries; ++i) {
          scale[i] = static_cast<int32_t>(folded[i]) << kFixedPointFractionBits;
        }
      } else {
        std::memcpy(scale, t.fScale_buffer->Buffer_int32(), kScaleTableEntries * sizeof(int32_t));
      }
      if (t.fBlack_1D_rows != 0) {
        putPlane(*rows_table, plane, t.fBlack_1D_buffer->Buffer_int32(), t.fBlack_1D_rows);
      }
      if (t.fBlack_2D_rows != 0) {
        putPlane(*pattern_table, plane, t.fBlack_2D_buffer->Buffer_int32(),
                 t.fBlack_2D_rows * t.fBlack_2D_cols);
      }
    }
  }
  for (const auto &table : {rows_table, pattern_table, scale_table}) {
    if (table && !uploadAndHold(table, chain)) return false;
  }

  const DngStorageType dst_storage = float_output ? DngStorageType::kFloat32 : DngStorageType::kUint16;
  halide_buffer_t *output = chain.allocate(static_cast<int>(active.W()),
                                           static_cast<int>(active.H()),
                                           static_cast<int>(planes), dst_storage);
  if (output == nullptr) return false;
  const int32_t source_left = active.l - source.bounds.l;
  const int32_t source_top = active.t - source.bounds.t;

  ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("dng_linearize", output);
  request.segmented.push_back({source.buf, ceyx::GpuBindingRole::kInput,
                               [source_left, source_top](const ceyx::GpuRect &tile) {
                                 return ceyx::GpuRect{tile.x0 + source_left, tile.y0 + source_top,
                                                      tile.x1 + source_left, tile.y1 + source_top};
                               }});
  halide_buffer_t *const rows_buffer = rows_table->raw_buffer();
  halide_buffer_t *const pattern_buffer = pattern_table->raw_buffer();
  halide_buffer_t *const scale_buffer = scale_table ? scale_table->raw_buffer() : nullptr;
  request.fixed.push_back(rows_buffer);
  request.fixed.push_back(pattern_buffer);
  if (scale_buffer != nullptr) request.fixed.push_back(scale_buffer);
  const int32_t r2 = static_cast<int32_t>(pattern_rows);
  const int32_t c2 = static_cast<int32_t>(pattern_cols);
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        halide_buffer_t *const src = crops[1];
        halide_buffer_t *const dst = crops[0];
        switch (source.storage_type) {
          case DngStorageType::kUint16:
            return (mosaic ? dng_linearize_u16_mosaic : dng_linearize_u16_interleaved)(
                src, source_left, source_top, rows_buffer, pattern_buffer, r2, c2, scale_buffer,
                dst);
          case DngStorageType::kUint32:
            return mosaic ? dng_linearize_u32_mosaic(src, source_left, source_top, rows_buffer,
                                                     pattern_buffer, r2, c2, scale_scalar, dst)
                          : dng_linearize_u32_interleaved(src, source_left, source_top,
                                                          rows_buffer, pattern_buffer, r2, c2,
                                                          scale_buffer, dst);
          case DngStorageType::kFloat32:
            return mosaic ? dng_linearize_f32_mosaic(src, source_left, source_top, rows_buffer,
                                                     pattern_buffer, r2, c2, scale_scalar, dst)
                          : dng_linearize_f32_interleaved(src, source_left, source_top,
                                                          rows_buffer, pattern_buffer, r2, c2,
                                                          scale_buffer, dst);
        }
        return -1;
      });
  if (rc != 0) {
    std::fprintf(stderr, "[Linearize] kernel (pixel type %u, %u planes) failed: rc=%d (expected 0)\n",
                 static_cast<unsigned>(src_type), static_cast<unsigned>(planes), rc);
    return false;
  }
  chain.replace(DngDeviceImage{output, dng_rect(active.H(), active.W()), planes, dst_storage,
                               float_output ? kFloatImagePixelRange : kSdkPixelRange16, dst_type});
  return true;
}
