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

bool dng_opcode_gpu_gainmap(dng_host &, dng_negative &, dng_opcode &opcode,
                            DngDeviceOpcodeChain &chain) {
  const DngDeviceImage image = chain.current();
  const auto &gain_map = static_cast<const dng_opcode_GainMap &>(opcode);
  dng_opcode_gpu_check_float_buffer_type(image.source_pixel_type, false);
  if (!dng_opcode_gpu_planes_supported("GainMap", image.planes)) return false;
  const bool mosaic = image.planes == kOpcodeMosaicPlanes;
  // A float image (float32 storage) runs the _f32 archives. ponytail: they keep
  // the family's signature and never read the load table; the 16-bit table is bound there.
  const bool is_float = image.source_pixel_type == ttFloat;
  const uint32_t *const u16_to_f32_table =
      is_float ? dng_opcode_gpu_u16_to_f32(kSdkPixelRange16)
               : dng_opcode_gpu_u16_to_f32_checked("GainMap", image.pixel_range);
  if (u16_to_f32_table == nullptr) return false;
  const bool eight_bit = image.pixel_range == kSdkPixelRange8;
  DngAreaSpecArgs area;
  if (!dng_opcode_gpu_area_args(gain_map.AreaSpec(), image, area)) return true;  // no pixel changes

  dng_opcode_GainMap::GainSegments exported;
  gain_map.ExportSegments(image.bounds, image.planes, exported);
  if (exported.fArea.IsEmpty() || exported.fStart.empty()) return true;

  const int width = image.buf->dim[0].extent;
  const int height = image.buf->dim[1].extent;
  const int32_t segments = static_cast<int32_t>(exported.fStart.size());
  const int32_t records = segments * 2 * static_cast<int32_t>(exported.fPlanes);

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

void dng_opcode_gpu_gainmap_device_buffer_sizes(const dng_opcode &opcode,
                                                const DngDeviceImage &image,
                                                std::vector<uint64_t> &sizes) {
  dng_opcode_GainMap::GainSegments exported;
  static_cast<const dng_opcode_GainMap &>(opcode).ExportSegments(image.bounds, image.planes,
                                                                 exported);
  if (exported.fArea.IsEmpty() || exported.fStart.empty()) return;  // no upload
  // The Inputs buffers: column_segment, segment_gain, and u16_to_f32, which
  // only the integer kernels read (a buffer no kernel reads is never copied to
  // the device).
  const uint64_t records = uint64_t{exported.fStart.size()} * 2 * exported.fPlanes;
  sizes.push_back(sizeof(int32_t) * 2 * uint64_t{image.bounds.W()});
  sizes.push_back(sizeof(uint32_t) * records * image.bounds.H());
  if (image.source_pixel_type != ttFloat) {
    sizes.push_back(sizeof(uint32_t) * kOpcodeConversionEntries);
  }
}
