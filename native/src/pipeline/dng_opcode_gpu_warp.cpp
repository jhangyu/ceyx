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
#include "dng_warp_halide.h"
#include "rectilinear_warp.h"
#include "rectilinear_warp_p1.h"
#include "rectilinear_warp_p1_r255.h"
#include "rectilinear_warp_r255.h"
#include "stage3_segment_request.h"

namespace ew = ceyx_exact_warp;

namespace {
// DngDeviceImage::pixel_range of a widened 8-bit image and of a 16-bit one.
constexpr uint32_t kEightBitPixelRange = 255;
constexpr uint32_t kSixteenBitPixelRange = 65535;
}  // namespace

// One WarpRectilinear on the GPU opcode chain: the standalone warp kernel
// reads the chain's current image (3-plane RGB16, or the 2-D one-plane image
// of OpcodeList1/2 on a CFA mosaic) and writes a new chain-owned buffer with
// the same SDK bounds and plane count. A sole WarpRectilinear in OpcodeList3
// never gets here: it is fused into dng_stage3_device_dispatch or, unscaled,
// into the Stage-4 colour kernel. Every exact warp kernel shares one
// expression (dng_halide_utils.h exact warp).
bool dng_opcode_gpu_warp_rectilinear(dng_host&, dng_negative& negative, dng_opcode& opcode,
                                     DngDeviceOpcodeChain& chain) {
    const DngDeviceImage source = chain.current();
    const bool one_plane = source.planes == 1;
    if (!one_plane && source.planes != ew::kChannels) {
        std::fprintf(stderr, "[Warp] WarpRectilinear needs a 1- or 3-plane image, got %u planes\n",
                     static_cast<unsigned>(source.planes));
        return false;
    }
    // ponytail: uint16 storage only; the float instances are a later card (R2-float).
    if (source.storage_type != DngStorageType::kUint16) {
        std::fprintf(stderr, "[Warp] WarpRectilinear needs uint16 storage, got storage type %u\n",
                     static_cast<unsigned>(source.storage_type));
        return false;
    }
    const bool eight_bit = source.pixel_range == kEightBitPixelRange;
    if (!eight_bit && source.pixel_range != kSixteenBitPixelRange) {
        std::fprintf(stderr, "[Warp] WarpRectilinear needs pixel range %u or %u, got %u\n",
                     kEightBitPixelRange, kSixteenBitPixelRange, source.pixel_range);
        return false;
    }
    WarpRectilinearParams params;
    if (!extractWarpRectilinearParams(static_cast<const dng_opcode_WarpRectilinear&>(opcode),
                                      negative.PixelAspectRatio(), params)) {
        // AboutToApply already rejected invalid and no-op parameters; the
        // exact warp takes an opcode of 1 or 3 planes.
        std::fprintf(stderr, "[Warp] WarpRectilinear with %u planes rejected after AboutToApply\n",
                     static_cast<unsigned>(static_cast<const dng_opcode_WarpRectilinear&>(opcode)
                                               .WarpParams().fPlanes));
        return false;
    }
    if (one_plane) {
        // The SDK filter of a one-plane image propagates plane 0 to its only
        // plane and takes the clip windows over that plane alone
        // (dng_filter_warp: PropagateToAllPlanes (fDstPlanes), SrcArea); the
        // radial / tangential branch still follows every opcode plane
        // (IsRadNOPAll / IsTanNOPAll), which extractWarpRectilinearParams set.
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
    halide_buffer_t* output = chain.allocate(width, height, static_cast<int>(source.planes));
    if (output == nullptr) {
        return false;
    }

    ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("rectilinear_warp", output);
    request.segmented.push_back(
        {source.buf, ceyx::GpuBindingRole::kInput, [&](const ceyx::GpuRect& tile) {
             // Full rows: the kernel clamps columns to the source buffer's bounds.
             const ExactWarpTapRegion t = exactWarpTileTapRegion(in, tile);
             return ceyx::GpuRect{0, t.y_min, width, t.y_max + 1};
         }});
    addExactWarpFixedBindings(request, in);
    const ExactWarpKernelArguments warp = exactWarpKernelArguments(in);
    // One archive per plane count and pixel range (the SDK loads with
    // 1.0f / range and stores with the range).
    const auto kernel = one_plane ? (eight_bit ? rectilinear_warp_p1_r255 : rectilinear_warp_p1)
                                  : (eight_bit ? rectilinear_warp_r255 : rectilinear_warp);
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

bool dng_opcode_gpu_warp_fisheye(dng_host&, dng_negative&, dng_opcode& opcode,
                                 DngDeviceOpcodeChain&) {
    return dng_opcode_gpu_unimplemented(opcode);
}
