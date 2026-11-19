#ifndef DNG_WARP_POSITION_BOUND_H_
#define DNG_WARP_POSITION_BOUND_H_

#include "dng_warp_halide.h"

class dng_rect;

// Error bound of the exact warp's double-f32 fast position (proof:
// docs/logs/2026-11-20/warpopt2/P/BOUND_PROOF.md).
//
// The fast path the bound covers evaluates, per pixel and plane, the SDK's
// dng_filter_warp::GetSrcPixelPosition operation sequence of the image's
// branch (radial, tangential or both; the order of dng_warp_halide.cpp
// sdkSrcPixelPosition) on double-f32 values (hi + lo, two strict f32):
//  - every input real64 d (the per-row and per-column table values, K0..K3,
//    kt0, kt1, 2*kt0, 2*kt1, center, fNormRadius, fPixelScaleVInv) enters as
//    h = (float) d, l = (float) (d - h), rounded to nearest, then
//    renormalized: hi = h + l, lo = l - (hi - h) (so hi == (float) (hi + lo));
//  - every real64 add is AccurateDWPlusDW, every real64 multiply is
//    DWTimesDW1 with an exact TwoProd (Dekker / Veltkamp split, no FMA);
//  - Min_real64 (rr, 1.0) gives (1, 0) exactly when hi + lo >= 1, else rr.
// For every pixel and plane the real value hi + lo of the resulting source
// position differs from the SDK's real64 sPos by less than bound_in_pixels on
// each axis, whether the device keeps f32 subnormals or flushes subnormal
// operands and results to zero, provided the pixel passes the small-word
// guard: no word (hi or lo) of a double-f32 value computed in the kernel and
// used as an operand of an add or multiply is non-zero with magnitude below
// 2^-100; a pixel that fails it takes the emulated path.
// The SDK bin floor (32 * sPos) equals floor (32 * (hi + lo)) when the real
// interval [hi + lo - bound, hi + lo + bound] holds no multiple of 1/32 and
// hi + lo - bound >= 0; the kernel's test of that condition must be exact or
// conservative. Anything else takes the emulated real64 path.
struct WarpPositionBound {
    // Upper bound in source pixels, rounded up to float.
    float bound_in_pixels = 0.0f;
    // False when the proof's preconditions do not hold for this image; the
    // kernel then runs the emulated real64 path for every pixel.
    bool fast_path_allowed = false;
};

// `bounds` are the SDK bounds of the warped image (the ones passed to
// buildExactWarpInputs).
WarpPositionBound computeWarpPositionBound(const WarpRectilinearParams& params,
                                           const dng_rect& bounds);

#endif  // DNG_WARP_POSITION_BOUND_H_
