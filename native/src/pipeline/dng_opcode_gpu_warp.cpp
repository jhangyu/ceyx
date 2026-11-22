// The warp steps of the GPU opcode chain (dng_opcode_gpu_kinds.h). The exact
// warp inputs and the Stage-3 warp routes live in dng_warp_halide.cpp.

#include <cstdio>
#include <memory>

#include <dng_host.h>
#include <dng_lens_correction.h>
#include <dng_negative.h>
#include <dng_rect.h>

#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_opcode_gpu_pixel_range.h"
#include "dng_pixel_range.h"
#include "dng_warp_fisheye.h"
#include "dng_warp_fisheye_f32.h"
#include "dng_warp_fisheye_p1.h"
#include "dng_warp_fisheye_p1_f32.h"
#include "dng_warp_fisheye_p1_r255.h"
#include "dng_warp_fisheye_r255.h"
#include "dng_warp_halide.h"
#include "rectilinear_warp.h"
#include "rectilinear_warp_f32.h"
#include "rectilinear_warp_p1.h"
#include "rectilinear_warp_p1_f32.h"
#include "rectilinear_warp_p1_r255.h"
#include "rectilinear_warp_r255.h"
#include "stage3_segment_request.h"

namespace ew = ceyx_exact_warp;

namespace {

// One warp opcode on the GPU opcode chain: the warp kernel reads the chain's
// current image (3-plane RGB16, or the 2-D one-plane image of OpcodeList1/2
// on a CFA mosaic) and writes a new chain-owned buffer with the same SDK
// bounds and plane count. `params` are the opcode's parameters as
// buildExactWarpInputs takes them; params.model picks the kernels.
bool runExactWarp(const char* name, WarpRectilinearParams params, DngDeviceOpcodeChain& chain) {
    const DngDeviceImage source = chain.current();
    // SDK: a ttLong Stage 1 image raises not_yet_implemented (warp is float-only for it); bytes are accepted.
    dng_opcode_gpu_check_float_buffer_type(source.source_pixel_type, false);
    const bool one_plane = source.planes == 1;
    if (!one_plane && source.planes != ew::kChannels) {
        std::fprintf(stderr, "[Warp] %s needs a 1- or 3-plane image, got %u planes\n", name,
                     static_cast<unsigned>(source.planes));
        return false;
    }
    // A float image (float32 storage) runs the _f32 archives: no pixel range.
    const bool is_float = source.source_pixel_type == ttFloat;
    const bool eight_bit = source.pixel_range == kSdkPixelRange8;
    if (!is_float && !eight_bit && source.pixel_range != kSdkPixelRange16) {
        std::fprintf(stderr, "[Warp] %s needs pixel range %u or %u, got %u\n", name,
                     kSdkPixelRange8, kSdkPixelRange16, source.pixel_range);
        return false;
    }
    if (one_plane) {
        // The SDK filter of a one-plane image propagates plane 0 to its only
        // plane and takes the clip windows over that plane alone
        // (dng_filter_warp: PropagateToAllPlanes (fDstPlanes), SrcArea); the
        // radial / tangential branch still follows every opcode plane
        // (IsRadNOPAll / IsTanNOPAll), which the caller set.
        params.planes = 1;
    }
    const int width = source.buf->dim[0].extent;
    const int height = source.buf->dim[1].extent;
    if (width != source.bounds.W() || height != source.bounds.H()) {
        std::fprintf(stderr, "[Warp] device image %dx%d does not match its bounds %dx%d\n",
                     width, height, source.bounds.W(), source.bounds.H());
        return false;
    }

    std::shared_ptr<ExactWarpInputs> inputs = buildExactWarpInputs(source.bounds, params);
    if (inputs == nullptr) {
        return false;
    }
    chain.hold(inputs);
    ExactWarpInputs& in = *inputs;
    halide_buffer_t* output =
        chain.allocate(width, height, static_cast<int>(source.planes), source.storage_type);
    if (output == nullptr) {
        return false;
    }

    ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request(name, output);
    request.segmented.push_back(
        {source.buf, ceyx::GpuBindingRole::kInput, [&](const ceyx::GpuRect& tile) {
             // Full rows: the kernel clamps columns to the source buffer's bounds.
             const ExactWarpTapRegion t = exactWarpTileTapRegion(in, tile);
             return ceyx::GpuRect{0, t.y_min, width, t.y_max + 1};
         }});
    addExactWarpFixedBindings(request, in);
    const ExactWarpKernelArguments warp = exactWarpKernelArguments(in);
    // One archive per lens model, plane count and pixel range (the SDK loads
    // with 1.0f / range and stores with the range), and per lens model and
    // plane count for float; every archive takes the same arguments (the
    // fisheye ignores warp_mode: it has only the radial branch).
    const bool fisheye = params.model == WarpLensModel::kFisheye;
    const auto kernel =
        is_float ? (one_plane ? (fisheye ? dng_warp_fisheye_p1_f32 : rectilinear_warp_p1_f32)
                              : (fisheye ? dng_warp_fisheye_f32 : rectilinear_warp_f32))
        : one_plane ? (eight_bit ? (fisheye ? dng_warp_fisheye_p1_r255 : rectilinear_warp_p1_r255)
                                 : (fisheye ? dng_warp_fisheye_p1 : rectilinear_warp_p1))
                    : (eight_bit ? (fisheye ? dng_warp_fisheye_r255 : rectilinear_warp_r255)
                                 : (fisheye ? dng_warp_fisheye : rectilinear_warp));
    const int rc = ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect&,
                                                        halide_buffer_t* const* crops) {
        return kernel(crops[1], warp.params, warp.mode,
                      source.bounds.l, source.bounds.t,
                      warp.row_terms, warp.column_terms,
                      warp.tile_bounds,
                      crops[0]);
    });
    if (rc != 0) {
        return false;
    }
    // Same bounds, planes, storage, pixel range and source type; new buffer.
    DngDeviceImage warped = source;
    warped.buf = output;
    chain.replace(warped);
    return true;
}

}  // namespace

// A sole WarpRectilinear in OpcodeList3 never gets here: it is fused into
// dng_stage3_device_dispatch or, unscaled, into the Stage-4 colour kernel.
// Every exact warp kernel shares one expression (dng_halide_utils.h exact
// warp).
bool dng_opcode_gpu_warp_rectilinear(dng_host&, dng_negative& negative, dng_opcode& opcode,
                                     DngDeviceOpcodeChain& chain) {
    WarpRectilinearParams params;
    if (!extractWarpRectilinearParams(static_cast<const dng_opcode_WarpRectilinear&>(opcode),
                                      negative, params)) {
        // AboutToApply already rejected invalid and no-op parameters.
        std::fprintf(stderr, "[Warp] WarpRectilinear with %u planes rejected after AboutToApply\n",
                     static_cast<unsigned>(static_cast<const dng_opcode_WarpRectilinear&>(opcode)
                                               .WarpParams().fPlanes));
        return false;
    }
    return runExactWarp("rectilinear_warp", params, chain);
}

// WarpFisheye in any opcode list: the SDK's dng_filter_warp with the fisheye
// parameters, which always take the radial-only branch
// (dng_warp_params_fisheye: IsRadNOP false, IsTanNOP true); the tangential
// words stay 0 and are never read.
bool dng_opcode_gpu_warp_fisheye(dng_host&, dng_negative& negative, dng_opcode& opcode,
                                 DngDeviceOpcodeChain& chain) {
    // The SDK's reader and AboutToApply (IsValidForNegative) already limited
    // fPlanes to 1..kMaxColorPlanes, one block each in rad_params64.
    return runExactWarp("dng_warp_fisheye",
                        warpFisheyeParams(static_cast<const dng_opcode_WarpFisheye&>(opcode), negative), chain);
}

bool dng_opcode_gpu_warp_device_buffer_sizes(dng_negative& negative, const dng_opcode& opcode,
                                             const DngDeviceImage& image, uint32_t& chain_images,
                                             std::vector<uint64_t>& sizes) {
    chain_images = 0;
    WarpRectilinearParams params;
    if (opcode.OpcodeID() == dngOpcode_WarpFisheye) {
        params = warpFisheyeParams(static_cast<const dng_opcode_WarpFisheye&>(opcode), negative);
    } else if (!extractWarpRectilinearParams(static_cast<const dng_opcode_WarpRectilinear&>(opcode),
                                             negative, params)) {
        // Invalid or no-op parameters: AboutToApply skips the step or the
        // decode fails before the warp allocates.
        return true;
    }
    if (image.planes == 1) params.planes = 1;  // as runExactWarp
    // The runExactWarp output image and its ExactWarpInputs.
    chain_images = 1;
    exactWarpDeviceBufferSizes(image.bounds, params, sizes);
    return true;
}
