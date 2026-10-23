#ifndef DNG_WARP_HALIDE_H_
#define DNG_WARP_HALIDE_H_

#include <cstdint>

#include <dng_auto_ptr.h>
#include <dng_image.h>

class dng_negative;
class dng_opcode_WarpRectilinear;

struct WarpRectilinearParams {
    uint32_t planes = 0;
    float rad_params[4][4] = {};
    float tan_params[4][2] = {};
    float center_h = 0.5f;
    float center_v = 0.5f;
    float pixel_aspect_ratio = 1.0f;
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

// OpcodeList3 host step: one WarpRectilinear applied in place to a host image
// through the standalone GPU warp kernel. Used only when OpcodeList3 is not a
// sole WarpRectilinear (that case is fused into Stage3 on the device).
bool apply_warp_rectilinear_to_image(dng_negative& negative,
                                     const dng_opcode_WarpRectilinear& opcode,
                                     AutoPtr<dng_image>& image);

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

// The device-resident Stage3 buffer (device-dirty; the GPU may still be
// writing it). Valid until dng_stage3_device_release.
halide_buffer_t* dng_stage3_device_buffer(DngStage3DeviceHandle* handle);

// One device-to-host copy into an interleaved RGB16 host image whose rows are
// `row_step_elements` uint16 apart. The OpcodeList3 host step only.
bool dng_stage3_device_copy_to_host(DngStage3DeviceHandle* handle,
                                    uint16_t* dst_interleaved_rgb,
                                    int32_t row_step_elements);

// Frees the handle and whatever device allocation it still owns. Null is a no-op.
void dng_stage3_device_release(DngStage3DeviceHandle* handle);

#endif  // DNG_WARP_HALIDE_H_
