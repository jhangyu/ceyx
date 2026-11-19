#include "dng_warp_sdk_geometry.h"

#include <dng_point.h>
#include <dng_utils.h>

// This file is compiled with -ffp-contract=off (cmake/pipeline.cmake), like
// the DNG SDK: it repeats SDK arithmetic operation by operation.

SdkWarpGeometry buildSdkWarpGeometry(const dng_rect& bounds, const WarpRectilinearParams& params) {
    SdkWarpGeometry g;
    g.bounds = bounds;
    g.pixel_scale_v = 1.0 / params.pixel_aspect_ratio64;
    g.pixel_scale_v_inv = 1.0 / g.pixel_scale_v;
    g.rad_nop = params.is_rad_nop_all;
    g.tan_nop = params.is_tan_nop_all;
    g.center_h = Lerp_real64(static_cast<real64>(bounds.l), static_cast<real64>(bounds.r),
                             params.center_h64);
    g.center_v = Lerp_real64(static_cast<real64>(bounds.t), static_cast<real64>(bounds.b),
                             params.center_v64);
    dng_rect square_bounds(bounds);
    square_bounds.b = square_bounds.t +
                      Round_int32(g.pixel_scale_v * static_cast<real64>(square_bounds.H()));
    const dng_point_real64 square_center(
        Lerp_real64(static_cast<real64>(square_bounds.t), static_cast<real64>(square_bounds.b),
                    params.center_v64),
        Lerp_real64(static_cast<real64>(square_bounds.l), static_cast<real64>(square_bounds.r),
                    params.center_h64));
    g.norm_radius = MaxDistancePointToRect(square_center, square_bounds);
    g.inv_norm_radius = 1.0 / g.norm_radius;
    for (int plane = 0; plane < ceyx_exact_warp::kChannels; ++plane) {
        const int from = plane < static_cast<int>(params.planes) ? plane : 0;
        for (int i = 0; i < 4; ++i) g.rad[plane][i] = params.rad_params64[from][i];
        for (int i = 0; i < 2; ++i) g.tan[plane][i] = params.tan_params64[from][i];
    }
    return g;
}

SdkWarpAxisTerms sdkWarpRowTerms(const SdkWarpGeometry& g, real64 dst_v) {
    SdkWarpAxisTerms t;
    t.diff = dst_v - g.center_v;
    t.norm = t.diff * g.inv_norm_radius;
    t.scaled = t.norm * g.pixel_scale_v;
    t.sqr = t.scaled * t.scaled;
    return t;
}

SdkWarpAxisTerms sdkWarpColumnTerms(const SdkWarpGeometry& g, real64 dst_h) {
    SdkWarpAxisTerms t;
    t.diff = dst_h - g.center_h;
    t.norm = t.diff * g.inv_norm_radius;
    t.scaled = t.norm;
    t.sqr = t.scaled * t.scaled;
    return t;
}
