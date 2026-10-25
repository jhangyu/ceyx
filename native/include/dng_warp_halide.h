#ifndef DNG_WARP_HALIDE_H_
#define DNG_WARP_HALIDE_H_

#include <cstdint>

class dng_opcode_WarpRectilinear;

struct WarpRectilinearParams {
    uint32_t planes = 0;
    double rad_params64[4][4] = {};
    double tan_params64[4][2] = {};
    double center_h64 = 0.5;
    double center_v64 = 0.5;
    double pixel_aspect_ratio64 = 1.0;
    bool is_rad_nop_all = false;
    bool is_tan_nop_all = false;
};

bool extractWarpRectilinearParams(const dng_opcode_WarpRectilinear& opcode,
                                  double pixelAspectRatio,
                                  WarpRectilinearParams& params);

// No radial or tangential distortion. Drives the fused kernel at warmup.
WarpRectilinearParams identityWarpRectilinearParams();

// Opaque handle forward-declaration needs the Halide C runtime type.
struct halide_buffer_t;

// Stage3 on the device. `warp` == nullptr runs the bilinear demosaic; a
// non-null `warp` runs the fused demosaic + WarpRectilinear kernel. The output
// is an interleaved RGB16 buffer that exists only on the device
// (host == nullptr), owned by the handle. `src_bayer` must stay valid until
// the handle is released. `red_x` / `red_y` are the CFA phase (see
// dng_mosaic_halide.h); they must come from the file's CFAPattern tag.
// `arena` (the calling lane's, may be nullptr) holds the upload of the mosaic
// and, when `stage3_stays_on_device` (Stage4 reads the output on the device,
// no host step), the output itself; without it Halide allocates both.
// Returns nullptr when the dispatch fails.
struct DngStage3DeviceHandle;
namespace ceyx {
class RawPersistentDeviceArena;
}
DngStage3DeviceHandle* dng_stage3_device_dispatch(const uint16_t* src_bayer,
                                                  int width,
                                                  int height,
                                                  const WarpRectilinearParams* warp,
                                                  int red_x,
                                                  int red_y,
                                                  ceyx::RawPersistentDeviceArena* arena,
                                                  bool stage3_stays_on_device);

// The dispatch output: the device-resident Stage3 before OpcodeList3 (or
// after it, when the sole WarpRectilinear was fused). It seeds the GPU opcode
// chain (dng_opcode_gpu.h), whose warp step is dng_opcode_gpu_warp_rectilinear
// (dng_opcode_gpu_kinds.h, defined in dng_warp_halide.cpp). Valid until
// dng_stage3_device_release.
halide_buffer_t* dng_stage3_device_buffer(DngStage3DeviceHandle* handle);

// Frees the handle and whatever device allocation it still owns. Null is a no-op.
void dng_stage3_device_release(DngStage3DeviceHandle* handle);

#endif  // DNG_WARP_HALIDE_H_
