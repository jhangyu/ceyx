// DeltaPerRow, DeltaPerColumn, ScalePerRow, ScalePerColumn on the GPU opcode
// chain (OL3_GPU_DESIGN.md 3.6-3.9; kernel generators/DngOpcodeRowColGenerator.cpp).
// The kernel runs in place on the chain's current image.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <dng_misc_opcodes.h>
#include <dng_opcodes.h>
#include <dng_tag_types.h>

#include "HalideBuffer.h"
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_opcode_gpu_pixel_range.h"
#include "dng_opcode_rowcol.h"
#include "dng_opcode_rowcol_p1.h"
#include "dng_opcode_rowcol_p1_r255.h"
#include "dng_opcode_rowcol_r255.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {

constexpr uint32_t kRgbPlanes = 3;     // archive dng_opcode_rowcol (3-D interleaved)
constexpr uint32_t kMosaicPlanes = 1;  // archive dng_opcode_rowcol_p1 (2-D)

// What one family opcode contributes to the kernel: the SDK table, the scale
// the SDK applies to it, and the axis.
struct RowColSource {
  const dng_area_spec *area = nullptr;
  const real32 *table = nullptr;
  real32 table_scale = 1.0f;  // Delta*: fScale of the SDK; Scale*: 1 (unused)
  bool is_scale = false;
  bool by_column = false;
};

bool describe(dng_opcode &opcode, RowColSource &out) {
  switch (opcode.OpcodeID()) {
    case dngOpcode_DeltaPerRow: {
      auto &op = static_cast<dng_opcode_DeltaPerRow &>(opcode);
      // The SDK sets fScale in BufferPixelType when it applies the opcode to a
      // 16-bit image; ask the SDK itself for the same value.
      op.BufferPixelType(ttShort);
      out = {&op.AreaSpec(), op.Table32(), op.TableScale(), false, false};
      return true;
    }
    case dngOpcode_DeltaPerColumn: {
      auto &op = static_cast<dng_opcode_DeltaPerColumn &>(opcode);
      op.BufferPixelType(ttShort);
      out = {&op.AreaSpec(), op.Table32(), op.TableScale(), false, true};
      return true;
    }
    case dngOpcode_ScalePerRow: {
      auto &op = static_cast<dng_opcode_ScalePerRow &>(opcode);
      out = {&op.AreaSpec(), op.Table32(), 1.0f, true, false};
      return true;
    }
    case dngOpcode_ScalePerColumn: {
      auto &op = static_cast<dng_opcode_ScalePerColumn &>(opcode);
      out = {&op.AreaSpec(), op.Table32(), 1.0f, true, true};
      return true;
    }
    default:
      return false;
  }
}

// Kernel inputs that must outlive the asynchronous dispatch.
struct KernelInputs {
  Buffer<uint32_t> table;
  Buffer<uint32_t> u16_to_f32;
  std::vector<uint32_t> table_storage;
};

uint32_t floatBits(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

}  // namespace

bool dng_opcode_gpu_rowcol(dng_host &, dng_negative &, dng_opcode &opcode,
                           DngDeviceOpcodeChain &chain) {
  RowColSource source;
  if (!describe(opcode, source)) return dng_opcode_gpu_unimplemented(opcode);
  const DngDeviceImage image = chain.current();
  if (image.planes != kMosaicPlanes && image.planes != kRgbPlanes) {
    std::fprintf(stderr, "[OpcodeGpu] %s needs a %u- or %u-plane image, got %u planes\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()), kMosaicPlanes, kRgbPlanes,
                 static_cast<unsigned>(image.planes));
    return false;
  }
  const bool mosaic = image.planes == kMosaicPlanes;
  const uint32_t *const u16_to_f32_table = dng_opcode_gpu_u16_to_f32(image.pixel_range);
  if (u16_to_f32_table == nullptr) {
    std::fprintf(stderr, "[OpcodeGpu] %s needs pixel range %u or %u, got %u\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()), kOpcodePixelRange8, kOpcodePixelRange16,
                 image.pixel_range);
    return false;
  }
  const bool eight_bit = image.pixel_range == kOpcodePixelRange8;
  DngAreaSpecArgs args;
  if (!dng_opcode_gpu_area_args(*source.area, image, args)) return true;  // touches no pixel

  // An empty spec area covers the whole image (dng_area_spec::Overlap,
  // dng_misc_opcodes.cpp:225-228) but the SDK still indexes its table from the
  // spec's own origin (:1011-1013, :1219-1221, :1399-1401) and the table has
  // ceil(spec extent / pitch) entries (:872-875). The SDK result is defined only
  // while every index is inside the table, and (:1022, :1223) only without pitch
  // phase, because Overlap returns the tile and each SDK tile restarts the phase
  // at its own origin. Anything else is an SDK out-of-bounds read or depends on
  // the SDK tile grid: no reference exists, so it is refused.
  const dng_rect spec_area = source.area->Area();
  const bool whole_image = spec_area.IsEmpty();
  int32_t index0 = source.by_column ? args.col_index0 : args.row_index0;
  if (whole_image) {
    const int32_t first = source.by_column ? image.bounds.l : image.bounds.t;
    const int32_t last = source.by_column ? image.bounds.r : image.bounds.b;
    const int32_t origin = source.by_column ? spec_area.l : spec_area.t;
    const uint32_t entries = source.by_column ? spec_area.W() : spec_area.H();
    if (source.area->RowPitch() != 1 || source.area->ColPitch() != 1 || first < origin ||
        static_cast<int64_t>(last) - origin > entries) {
      std::fprintf(stderr,
                   "[OpcodeGpu] %s has an empty area spec: the SDK table (%u entries from %d) does "
                   "not cover image rows/columns [%d, %d) with pitch %u x %u\n",
                   dng_opcode_gpu_name(opcode.OpcodeID()), entries, origin, first, last,
                   source.area->RowPitch(), source.area->ColPitch());
      return false;
    }
    index0 = first - origin;
  }

  const int width = image.buf->dim[0].extent;
  const int height = image.buf->dim[1].extent;
  auto inputs = std::make_shared<KernelInputs>();
  chain.hold(inputs);

  // Expand the SDK table to one entry per buffer row / column; entries the
  // opcode does not target stay 0 and are never used.
  inputs->table_storage.assign(static_cast<size_t>(std::max(width, height)), 0);
  const int32_t begin = source.by_column ? args.left : args.top;
  const int32_t end = source.by_column ? args.right : args.bottom;
  const int32_t pitch = source.by_column ? args.col_pitch : args.row_pitch;
  for (int32_t at = begin, k = index0; at < end; at += pitch, ++k) {
    // Delta: the SDK's `table[k] * fScale` (one real32 multiply).
    inputs->table_storage[at] =
        floatBits(source.is_scale ? source.table[k] : source.table[k] * source.table_scale);
  }

  const int table_size = static_cast<int>(std::max(width, height));
  inputs->table = Buffer<uint32_t>(inputs->table_storage.data(), table_size);
  inputs->u16_to_f32 = Buffer<uint32_t>(const_cast<uint32_t *>(u16_to_f32_table), kOpcodeConversionEntries);
  inputs->table.set_host_dirty();
  inputs->u16_to_f32.set_host_dirty();

  // In place: input and output are the same allocation, and each output pixel
  // reads only its own input pixel.
  ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("dng_opcode_rowcol", image.buf);
  request.segmented.push_back(ceyx::stage3_pointwise_input(image.buf));
  request.fixed.push_back(inputs->table.raw_buffer());
  request.fixed.push_back(inputs->u16_to_f32.raw_buffer());
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        const auto kernel = mosaic ? (eight_bit ? dng_opcode_rowcol_p1_r255 : dng_opcode_rowcol_p1)
                                   : (eight_bit ? dng_opcode_rowcol_r255 : dng_opcode_rowcol);
        return kernel(crops[1], inputs->table.raw_buffer(), inputs->u16_to_f32.raw_buffer(),
                      args.top, args.left, args.bottom, args.right, args.plane_begin,
                      args.plane_end, args.row_pitch, args.col_pitch, source.is_scale ? 1 : 0,
                      source.by_column ? 1 : 0, crops[0]);
      });
  if (rc != 0) {
    std::fprintf(stderr, "[OpcodeGpu] %s kernel failed rc=%d\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()), rc);
    return false;
  }
  return true;
}
