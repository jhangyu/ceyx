// GainMap on the GPU opcode chain (OL3_GPU_DESIGN.md 3.3; kernel
// generators/DngOpcodeGainMapGenerator.cpp).
//
// The SDK's gain depends on its tile grid: ProcessArea restarts the
// interpolator at each tile's first target column. The SDK itself exports
// those restarts and the interpolator's float state per (plane, row, segment)
// (dng_opcode_GainMap::ExportSegments, SDK patch sdk_patches/dng_gain_map_*);
// the kernel does the per-pixel float steps. Runs in place on the chain image.
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <dng_gain_map.h>
#include <dng_opcodes.h>

#include "HalideBuffer.h"
#include "dng_halide_device.h"
#include "dng_opcode_gainmap.h"
#include "dng_opcode_gainmap_f32.h"
#include "dng_opcode_gainmap_p1.h"
#include "dng_opcode_gainmap_p1_f32.h"
#include "dng_opcode_gainmap_p1_r255.h"
#include "dng_opcode_gainmap_r255.h"
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_opcode_gpu_pixel_range.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {

// The step's plan, read by the builder and by the size function.
struct GainMapPlan {
  DngAreaSpecArgs area;
  dng_opcode_GainMap::GainSegments exported;
  int width = 0, height = 0;  // the image extent (its bounds)
  int32_t segments = 0;
  int32_t records = 0;  // {base, step} per (plane, segment)
};

// False when the step changes no pixel and uploads nothing.
bool planGainMap(const dng_opcode_GainMap &gain_map, const DngDeviceImage &image,
                 GainMapPlan &plan) {
  if (!dng_opcode_gpu_area_args(gain_map.AreaSpec(), image, plan.area)) return false;
  gain_map.ExportSegments(image.bounds, image.planes, plan.exported);
  if (plan.exported.fArea.IsEmpty() || plan.exported.fStart.empty()) return false;
  // Every chain buffer has the extent of its bounds (DngDeviceImage).
  plan.width = static_cast<int>(image.bounds.W());
  plan.height = static_cast<int>(image.bounds.H());
  plan.segments = static_cast<int32_t>(plan.exported.fStart.size());
  plan.records = plan.segments * 2 * static_cast<int32_t>(plan.exported.fPlanes);
  return true;
}

}  // namespace

bool dng_opcode_gpu_gainmap(dng_host &, dng_negative &, dng_opcode &opcode,
                            DngDeviceOpcodeChain &chain) {
  const DngDeviceImage image = chain.current();
  const auto &gain_map = static_cast<const dng_opcode_GainMap &>(opcode);
  dng_opcode_gpu_check_float_buffer_type(image.source_pixel_type, false);
  if (!dng_opcode_gpu_planes_supported("GainMap", image.planes)) return false;
  const bool mosaic = image.planes == kOpcodeMosaicPlanes;
  // A float image (float32 storage) runs the _f32 archives. ponytail: they keep
  // the family's signature and never read the load table; the 16-bit table is bound there.
  const bool is_float = dng_opcode_gpu_runs_float_kernels(image);
  const uint32_t *const u16_to_f32_table =
      is_float ? dng_opcode_gpu_u16_to_f32(kSdkPixelRange16)
               : dng_opcode_gpu_u16_to_f32_checked("GainMap", image.pixel_range);
  if (u16_to_f32_table == nullptr) return false;
  const bool eight_bit = image.pixel_range == kSdkPixelRange8;
  GainMapPlan plan;
  if (!planGainMap(gain_map, image, plan)) return true;  // no pixel changes
  const DngAreaSpecArgs &area = plan.area;
  const dng_opcode_GainMap::GainSegments &exported = plan.exported;
  const int width = plan.width;
  const int height = plan.height;
  const int32_t segments = plan.segments;
  const int32_t records = plan.records;

  // Kernel inputs live with the chain: the GPU may still be reading them.
  struct Inputs {
    std::vector<int32_t> column_data;
    std::vector<uint32_t> gain_data;
    Buffer<int32_t> column_segment;
    Buffer<uint32_t> segment_gain;
    Buffer<uint32_t> u16_to_f32;
  };
  auto inputs = std::make_shared<Inputs>();
  chain.hold(inputs);

  // Column x -> (segment holding x, x - segment start); buffer coordinates.
  inputs->column_data.assign(static_cast<size_t>(width) * 2, 0);
  int32_t s = 0;
  for (int32_t x = exported.fArea.l - image.bounds.l; x < exported.fArea.r - image.bounds.l; ++x) {
    const int32_t column = x + image.bounds.l;
    while (s + 1 < segments && exported.fStart[s + 1] <= column) ++s;
    inputs->column_data[x] = s;
    inputs->column_data[width + x] = column - exported.fStart[s];
  }
  // Buffer row y -> {base, step} bits of every (plane, segment); rows outside
  // the modified area stay zero (never targets).
  inputs->gain_data.assign(static_cast<size_t>(records) * height, 0);
  const int32_t area_rows = exported.fArea.H();
  for (uint32_t p = 0; p < exported.fPlanes; ++p) {
    for (int32_t r = 0; r < area_rows; ++r) {
      const real32 *from = &exported.fBaseStep[(static_cast<size_t>(p) * area_rows + r) * segments * 2];
      const int32_t y = exported.fArea.t + r - image.bounds.t;
      uint32_t *to = &inputs->gain_data[static_cast<size_t>(y) * records + p * segments * 2];
      std::memcpy(to, from, sizeof(uint32_t) * segments * 2);
    }
  }

  inputs->column_segment = Buffer<int32_t>(inputs->column_data.data(), width, 2);
  inputs->segment_gain = Buffer<uint32_t>(inputs->gain_data.data(), records, height);
  inputs->u16_to_f32 = Buffer<uint32_t>(const_cast<uint32_t *>(u16_to_f32_table), kOpcodeConversionEntries);
  inputs->column_segment.set_host_dirty();
  inputs->u16_to_f32.set_host_dirty();
  // Segmented (cropped by rows), so it must be on the device before cropping.
  inputs->segment_gain.set_host_dirty();
  if (inputs->segment_gain.copy_to_device(dng_halide_gpu_device_interface()) != 0) {
    std::fprintf(stderr, "[OpcodeGpu] GainMap segment table upload (%d x %d) failed\n", records,
                 height);
    return false;
  }

  // Input crops start on an aligned row by themselves (gpu_run_segmented).
  ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("dng_opcode_gainmap", image.buf);
  request.segmented.push_back(ceyx::stage3_pointwise_input(image.buf));
  request.segmented.push_back(
      {inputs->segment_gain.raw_buffer(), ceyx::GpuBindingRole::kInput,
       [records](const ceyx::GpuRect &tile) { return ceyx::GpuRect{0, tile.y0, records, tile.y1}; }});
  request.fixed = {inputs->column_segment.raw_buffer(), inputs->u16_to_f32.raw_buffer()};
  const int rc = ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect &,
                                                      halide_buffer_t *const *crops) {
    const auto kernel = is_float ? (mosaic ? dng_opcode_gainmap_p1_f32 : dng_opcode_gainmap_f32)
                        : mosaic ? (eight_bit ? dng_opcode_gainmap_p1_r255 : dng_opcode_gainmap_p1)
                                 : (eight_bit ? dng_opcode_gainmap_r255 : dng_opcode_gainmap);
    return kernel(crops[1], inputs->u16_to_f32.raw_buffer(), inputs->column_segment.raw_buffer(),
                  crops[2], segments, area.top, area.left, area.bottom, area.right,
                  area.plane_begin, area.plane_end, area.row_pitch, area.col_pitch, crops[0]);
  });
  if (rc != 0) {
    std::fprintf(stderr, "[OpcodeGpu] GainMap kernel failed rc=%d\n", rc);
    return false;
  }
  return true;
}

bool dng_opcode_gpu_gainmap_device_buffer_sizes(dng_host &, dng_negative &, dng_opcode &opcode,
                                                const DngDeviceImage &image, uint32_t &,
                                                std::vector<uint64_t> &sizes) {
  GainMapPlan plan;
  if (!planGainMap(static_cast<const dng_opcode_GainMap &>(opcode), image, plan)) return true;
  // The Inputs buffers: column_segment, segment_gain, and u16_to_f32, which
  // only the integer kernels read (a buffer no kernel reads is never copied to
  // the device).
  sizes.push_back(sizeof(int32_t) * 2 * static_cast<uint64_t>(plan.width));
  sizes.push_back(sizeof(uint32_t) * static_cast<uint64_t>(plan.records) *
                  static_cast<uint64_t>(plan.height));
  if (!dng_opcode_gpu_runs_float_kernels(image)) {
    sizes.push_back(sizeof(uint32_t) * kOpcodeConversionEntries);
  }
  return true;
}
