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
#include "dng_opcode_rowcol_f32.h"
#include "dng_opcode_rowcol_p1.h"
#include "dng_opcode_rowcol_p1_f32.h"
#include "dng_opcode_rowcol_p1_r255.h"
#include "dng_opcode_rowcol_r255.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {


// What one family opcode contributes to the kernel: the SDK table, the scale
// the SDK applies to it, and the axis.
struct RowColSource {
  const dng_area_spec *area = nullptr;
  const real32 *table = nullptr;
  real32 table_scale = 1.0f;  // Delta*: fScale of the SDK; Scale*: 1 (unused)
  bool is_scale = false;
  bool by_column = false;
};

// `pixel_type`: the SDK pixel type of the image (ttShort or ttFloat; Delta*
// refuse the others before this).
bool describe(dng_opcode &opcode, uint32_t pixel_type, RowColSource &out) {
  switch (opcode.OpcodeID()) {
    case dngOpcode_DeltaPerRow: {
      auto &op = static_cast<dng_opcode_DeltaPerRow &>(opcode);
      // The SDK sets fScale in BufferPixelType when it applies the opcode to
      // the image (1/65535 for 16-bit, 1 for float); ask the SDK itself.
      op.BufferPixelType(pixel_type);
      out = {&op.AreaSpec(), op.Table32(), op.TableScale(), false, false};
      return true;
    }
    case dngOpcode_DeltaPerColumn: {
      auto &op = static_cast<dng_opcode_DeltaPerColumn &>(opcode);
      op.BufferPixelType(pixel_type);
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
  const DngDeviceImage image = chain.current();
  const uint32_t id = opcode.OpcodeID();
  const bool is_scale = id == dngOpcode_ScalePerRow || id == dngOpcode_ScalePerColumn;
  // Delta* refuse an 8-bit image (BufferPixelType); Scale* take it.
  dng_opcode_gpu_check_float_buffer_type(image.source_pixel_type, !is_scale);
  // A float image (float32 storage) runs the _f32 archives.
  const bool is_float = image.source_pixel_type == ttFloat;
  RowColSource source;
  if (!describe(opcode, is_float ? ttFloat : ttShort, source)) return dng_opcode_gpu_unimplemented(opcode);
  if (!dng_opcode_gpu_planes_supported(dng_opcode_gpu_name(opcode.OpcodeID()), image.planes)) return false;
  const bool mosaic = image.planes == kOpcodeMosaicPlanes;
  // The SDK table has ceil(area extent / pitch) entries and an empty area
  // yields none, so the SDK would read past it; refuse instead. (A parsed file
  // never carries one: dng_misc_opcodes.cpp:142-160 throws on an empty area.)
  if (source.area->Area().IsEmpty()) {
    std::fprintf(stderr, "[OpcodeGpu] %s has an empty area: its table has no entries\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()));
    return false;
  }
  // ponytail: the _f32 archive keeps the family's signature and never reads the
  // load table; the 16-bit table is bound there.
  const uint32_t *const u16_to_f32_table =
      is_float ? dng_opcode_gpu_u16_to_f32(kSdkPixelRange16)
               : dng_opcode_gpu_u16_to_f32_checked(dng_opcode_gpu_name(id), image.pixel_range);
  if (u16_to_f32_table == nullptr) return false;
  const bool eight_bit = image.pixel_range == kSdkPixelRange8;
  DngAreaSpecArgs args;
  if (!dng_opcode_gpu_area_args(*source.area, image, args)) return true;  // touches no pixel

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
  const int32_t index0 = source.by_column ? args.col_index0 : args.row_index0;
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
        const auto kernel =
            is_float ? (mosaic ? dng_opcode_rowcol_p1_f32 : dng_opcode_rowcol_f32)
            : mosaic ? (eight_bit ? dng_opcode_rowcol_p1_r255 : dng_opcode_rowcol_p1)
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

void dng_opcode_gpu_rowcol_device_buffer_sizes(const DngDeviceImage &image,
                                               std::vector<uint64_t> &sizes) {
  // KernelInputs: the table with one entry per row / column, and the load
  // table, which only the integer kernels read (a buffer no kernel reads is
  // never copied to the device).
  sizes.push_back(sizeof(uint32_t) *
                  static_cast<uint64_t>(std::max(image.bounds.W(), image.bounds.H())));
  if (image.source_pixel_type != ttFloat) {
    sizes.push_back(sizeof(uint32_t) * kOpcodeConversionEntries);
  }
}
