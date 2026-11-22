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

// The step's plan, read by the builder and by the size function.
struct RowColPlan {
  RowColSource source;
  bool is_float = false;    // runs the _f32 archives (never reads the load table)
  bool touches_pixels = false;  // false: the step is a no-op and uploads nothing
  DngAreaSpecArgs args;
  int table_entries = 0;    // one entry per buffer row / column
};

// False with a stderr message when the step refuses the opcode.
bool planRowColumn(dng_opcode &opcode, const DngDeviceImage &image, RowColPlan &plan) {
  plan.is_float = dng_opcode_gpu_runs_float_kernels(image);
  if (!describe(opcode, plan.is_float ? ttFloat : ttShort, plan.source)) {
    return dng_opcode_gpu_unimplemented(opcode);
  }
  // The SDK table has ceil(area extent / pitch) entries and an empty area
  // yields none, so the SDK would read past it; refuse instead. (A parsed file
  // never carries one: dng_misc_opcodes.cpp:142-160 throws on an empty area.)
  if (plan.source.area->Area().IsEmpty()) {
    std::fprintf(stderr, "[OpcodeGpu] %s has an empty area: its table has no entries\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()));
    return false;
  }
  plan.touches_pixels = dng_opcode_gpu_area_args(*plan.source.area, image, plan.args);
  // Every chain buffer has the extent of its bounds (DngDeviceImage).
  plan.table_entries = static_cast<int>(std::max(image.bounds.W(), image.bounds.H()));
  return true;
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
  if (!dng_opcode_gpu_planes_supported(dng_opcode_gpu_name(opcode.OpcodeID()), image.planes)) return false;
  RowColPlan plan;
  if (!planRowColumn(opcode, image, plan)) return false;
  const RowColSource &source = plan.source;
  const DngAreaSpecArgs &args = plan.args;
  const bool is_float = plan.is_float;
  const bool mosaic = image.planes == kOpcodeMosaicPlanes;
  // ponytail: the _f32 archive keeps the family's signature and never reads the
  // load table; the 16-bit table is bound there.
  const uint32_t *const u16_to_f32_table =
      is_float ? dng_opcode_gpu_u16_to_f32(kSdkPixelRange16)
               : dng_opcode_gpu_u16_to_f32_checked(dng_opcode_gpu_name(id), image.pixel_range);
  if (u16_to_f32_table == nullptr) return false;
  const bool eight_bit = image.pixel_range == kSdkPixelRange8;
  if (!plan.touches_pixels) return true;

  auto inputs = std::make_shared<KernelInputs>();
  chain.hold(inputs);

  // Expand the SDK table to one entry per buffer row / column; entries the
  // opcode does not target stay 0 and are never used.
  inputs->table_storage.assign(static_cast<size_t>(plan.table_entries), 0);
  const int32_t begin = source.by_column ? args.left : args.top;
  const int32_t end = source.by_column ? args.right : args.bottom;
  const int32_t pitch = source.by_column ? args.col_pitch : args.row_pitch;
  const int32_t index0 = source.by_column ? args.col_index0 : args.row_index0;
  for (int32_t at = begin, k = index0; at < end; at += pitch, ++k) {
    // Delta: the SDK's `table[k] * fScale` (one real32 multiply).
    inputs->table_storage[at] =
        floatBits(source.is_scale ? source.table[k] : source.table[k] * source.table_scale);
  }

  inputs->table = Buffer<uint32_t>(inputs->table_storage.data(), plan.table_entries);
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

bool dng_opcode_gpu_rowcol_device_buffer_sizes(dng_host &, dng_negative &, dng_opcode &opcode,
                                               const DngDeviceImage &image, uint32_t &,
                                               std::vector<uint64_t> &sizes) {
  RowColPlan plan;
  if (!planRowColumn(opcode, image, plan)) return false;
  if (!plan.touches_pixels) return true;
  // KernelInputs: the table, and the load table, which only the integer
  // kernels read (a buffer no kernel reads is never copied to the device).
  sizes.push_back(sizeof(uint32_t) * static_cast<uint64_t>(plan.table_entries));
  if (!plan.is_float) sizes.push_back(sizeof(uint32_t) * kOpcodeConversionEntries);
  return true;
}
