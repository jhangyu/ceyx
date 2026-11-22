// Function-level harness of the GPU opcode chain (dng_opcode_gpu.h), for
// probes that compare one opcode step against the DNG SDK on the identical
// input image. Not used by the decode route.
#ifndef DNG_OPCODE_GPU_HARNESS_H_
#define DNG_OPCODE_GPU_HARNESS_H_

#include <cstdint>

#include <dng_auto_ptr.h>
#include <dng_image.h>

#include "ceyx_ffi_export.h"

class dng_host;
class dng_negative;
class dng_opcode_list;

struct DngOpcodeGpuRunStats {
  // Device-to-host copies counted (gpu_transfer_counters.h) while the chain
  // ran; the harness's own upload and download are outside the window.
  uint64_t device_to_host_copies = 0;
  uint64_t device_to_host_bytes = 0;
};

// The image the decode hands to the OpcodeList3 GPU chain, as a new host
// 16-bit image (one device-to-host copy, harness only). Call after
// negative.BuildStage2Image(host). Bayer: the GPU demosaic output (OpcodeList3
// is ignored, never fused). LinearRaw: the Stage 2 image.
CEYX_FFI_EXPORT bool dng_opcode_gpu_capture_pre_opcode3(dng_host &host, dng_negative &negative,
                                                        AutoPtr<dng_image> &image);

// Runs only the GPU opcode chain for `list` on an upload of `input` (16-bit)
// and downloads the result into a new host image whose bounds are the chain's
// SDK bounds afterwards. Returns false with a stderr message on failure; SDK
// exceptions (for example bad format) propagate. `stats` may be null.
CEYX_FFI_EXPORT bool dng_opcode_gpu_run_list_on_image(dng_host &host, dng_negative &negative,
                                                      const dng_opcode_list &list,
                                                      const dng_image &input,
                                                      AutoPtr<dng_image> &output,
                                                      DngOpcodeGpuRunStats *stats);

struct DngStage2DeviceBuildInfo {
  // The chain's seed (the raw Stage 1 upload) as the OpcodeList1 step got it.
  uint32_t seed_pixel_range = 0;        // SDK PixelRange() of the Stage 1 image
  uint32_t seed_source_pixel_type = 0;  // SDK pixel type of the Stage 1 image
  uint32_t seed_element_bytes = 0;      // 2 (uint16), 4 (uint32 or float32)
  // Device-to-host copies while Stage 2 was built (the download is outside).
  DngOpcodeGpuRunStats transfers;
};

// Builds the negative's Stage 2 on the GPU (CeyxNegative::BuildStage2OnDevice:
// one upload of the raw Stage 1, OpcodeList1, linearize with black, white,
// clamp and active-area crop; OpcodeList2 is not applied) and downloads it
// into a new host image: bounds = the active area at origin 0, pixel type
// ttShort (8/16-bit sources) or ttFloat (32-bit integer and float sources),
// as the SDK's Stage 2 before OpcodeList2. `negative` must come from
// ConcurrentDngHost::Make_dng_negative, after ReadStage1Image and instead of
// BuildStage2Image; its Stage 1 image is released. Returns false with a
// stderr message on failure; SDK exceptions propagate. `info` may be null.
CEYX_FFI_EXPORT bool dng_stage2_device_build(dng_host &host, dng_negative &negative,
                                             AutoPtr<dng_image> &output,
                                             DngStage2DeviceBuildInfo *info);

#endif  // DNG_OPCODE_GPU_HARNESS_H_
