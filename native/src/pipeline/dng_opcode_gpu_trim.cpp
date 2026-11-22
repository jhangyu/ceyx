// TrimBounds on the GPU opcode chain (OL3_GPU_DESIGN.md 3.11; kernel
// generators/DngOpcodeTrimCopyGenerator.cpp).
#include <cstdio>

#include <dng_exceptions.h>
#include <dng_misc_opcodes.h>
#include <dng_opcodes.h>

#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_opcode_gpu_pixel_range.h"
#include "dng_opcode_trim_copy.h"
#include "dng_opcode_trim_copy_f32.h"
#include "dng_opcode_trim_copy_p1.h"
#include "dng_opcode_trim_copy_p1_f32.h"
#include "dng_opcode_trim_copy_p1_u32.h"
#include "dng_opcode_trim_copy_u32.h"
#include "stage3_segment_request.h"

bool dng_opcode_gpu_trim(dng_host &, dng_negative &, dng_opcode &opcode,
                         DngDeviceOpcodeChain &chain) {
  const dng_rect trim = static_cast<const dng_opcode_TrimBounds &>(opcode).TrimRect();
  const DngDeviceImage source = chain.current();
  if (!dng_opcode_gpu_planes_supported("TrimBounds", source.planes)) return false;
  const bool mosaic = source.planes == kOpcodeMosaicPlanes;
  // The SDK's check (dng_opcode_TrimBounds::Apply), same error.
  if (trim.IsEmpty() || (trim & source.bounds) != trim) {
    ThrowBadFormat();
  }
  const int width = static_cast<int>(trim.W());
  const int height = static_cast<int>(trim.H());
  const int32_t dx = trim.l - source.bounds.l;
  const int32_t dy = trim.t - source.bounds.t;
  halide_buffer_t *output =
      chain.allocate(width, height, static_cast<int>(source.planes), source.storage_type);
  if (output == nullptr) return false;
  // One copy archive per storage type (the SDK's Trim keeps the pixels as they are).
  const bool is_float = source.storage_type == DngStorageType::kFloat32;
  const bool is_long = source.storage_type == DngStorageType::kUint32;

  ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("dng_opcode_trim_copy", output);
  request.segmented.push_back({source.buf, ceyx::GpuBindingRole::kInput,
                               [dx, dy](const ceyx::GpuRect &tile) {
                                 return ceyx::GpuRect{tile.x0 + dx, tile.y0 + dy, tile.x1 + dx,
                                                      tile.y1 + dy};
                               }});
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        const auto kernel =
            is_float ? (mosaic ? dng_opcode_trim_copy_p1_f32 : dng_opcode_trim_copy_f32)
            : is_long ? (mosaic ? dng_opcode_trim_copy_p1_u32 : dng_opcode_trim_copy_u32)
                      : (mosaic ? dng_opcode_trim_copy_p1 : dng_opcode_trim_copy);
        return kernel(crops[1], dx, dy, crops[0]);
      });
  if (rc != 0) {
    std::fprintf(stderr, "[OpcodeGpu] TrimBounds copy kernel failed rc=%d\n", rc);
    return false;
  }
  // dng_simple_image::Trim re-origins the image to (0, 0), so later opcodes see bounds (0, 0, H, W).
  // Storage, pixel range and source type stay those of the source image.
  DngDeviceImage trimmed = source;
  trimmed.buf = output;
  trimmed.bounds = dng_rect(trim.H(), trim.W());
  chain.replace(trimmed);
  return true;
}

bool dng_opcode_gpu_trim_device_buffer_sizes(dng_host &, dng_negative &, dng_opcode &,
                                             const DngDeviceImage &, uint32_t &chain_images,
                                             std::vector<uint64_t> &) {
  // The `output` image (the trim rectangle, never larger than the input).
  chain_images = 1;
  return true;
}
