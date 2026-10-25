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

#endif  // DNG_OPCODE_GPU_HARNESS_H_
