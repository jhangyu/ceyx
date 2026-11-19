#ifndef DNG_WARP_SDK_GEOMETRY_H_
#define DNG_WARP_SDK_GEOMETRY_H_

#include "dng_warp_halide.h"

#include <dng_rect.h>
#include <dng_types.h>

// The state of the SDK's dng_filter_warp after its constructor
// (SDK dng_lens_correction.cpp dng_filter_warp::dng_filter_warp) for a
// 3-plane image with SDK bounds `bounds`. Shared by the exact warp inputs
// (dng_warp_halide.cpp) and the fast-path position bound
// (dng_warp_position_bound.cpp).
struct SdkWarpGeometry {
    dng_rect bounds;
    real64 center_h = 0.0;
    real64 center_v = 0.0;
    real64 norm_radius = 1.0;
    real64 inv_norm_radius = 1.0;
    real64 pixel_scale_v = 1.0;
    real64 pixel_scale_v_inv = 1.0;
    bool rad_nop = false;
    bool tan_nop = false;
    // After PropagateToAllPlanes(3).
    real64 rad[ceyx_exact_warp::kChannels][4] = {};
    real64 tan[ceyx_exact_warp::kChannels][2] = {};
};

SdkWarpGeometry buildSdkWarpGeometry(const dng_rect& bounds, const WarpRectilinearParams& params);

// GetSrcPixelPosition's per-row (or per-column) terms of one destination
// coordinate: diff, diffNorm, diffNormScaled, diffNormSqr. For a column,
// scaled == norm (the SDK scales only v).
struct SdkWarpAxisTerms {
    real64 diff = 0.0;
    real64 norm = 0.0;
    real64 scaled = 0.0;
    real64 sqr = 0.0;
};

SdkWarpAxisTerms sdkWarpRowTerms(const SdkWarpGeometry& g, real64 dst_v);
SdkWarpAxisTerms sdkWarpColumnTerms(const SdkWarpGeometry& g, real64 dst_h);

#endif  // DNG_WARP_SDK_GEOMETRY_H_
