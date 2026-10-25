#ifndef CEYX_WARP_FIXED_POINT_H
#define CEYX_WARP_FIXED_POINT_H

// Fixed-point formats of the WarpRectilinear kernels (dng_demosaic_warp and
// rectilinear_warp). The host (src/pipeline/dng_warp_halide.cpp) converts the
// opcode parameters with these widths and the kernel expression
// (dng_halide_utils.h compute_warp_polynomial, build_warp_bicubic_expr) reads
// them, so both sides include this header and cannot drift.
//
// Why integers: in float, the GPU compilers fuse or split the multiply-adds of
// the sample position differently, so Metal and Vulkan put the sample into a
// different 1/32-pixel phase on ~0.4 % of the pixels of a 60 MP frame (up to
// 35 levels of output difference at sharp edges). Integer arithmetic has one
// result on every backend. Everything is 32-bit: Halide's Metal backend has no
// 64-bit integers, so wide products go through warp_mul_shift (exact floor of
// a * b / 2^q from 15-bit limbs).
//
//   pixel offsets from the center, center                 Q15  (|value| < 2^14 px)
//   radius (y: radius / pixel aspect scale)               Q14  (radius < 2^15 px)
//   normalized offsets u, v and rr                        Q29  (|u|, |v|, rr <= 1)
//   coefficients (radial term 0 stored as k0 - 1),
//   ratio - 1, tangential terms                           Q27  (|coefficient| < 1)
//   inverse radius                                        mantissa in [2^28, 2^29)
//                                                         and a shift in [15, 30]
//                                                         so that u = dx * m >> shift
//   sample displacement from the destination pixel        Q15
//   bicubic weights                                       exact integers, sum 2^17
//   bicubic row sums                                      Q12 before the column pass

namespace ceyx_warp {

constexpr int kOffsetBits = 15;
constexpr int kRadiusBits = 14;
constexpr int kNormalizedBits = 29;
constexpr int kCoefficientBits = 27;
constexpr int kInverseMantissaBits = 28;  // mantissa in [2^28, 2^29)
constexpr int kDisplacementBits = 15;
constexpr int kCubicWeightBits = 17;      // the cubic polynomial at n / 32 is an exact Q17 integer
constexpr int kRowBits = 12;              // row sums before the column pass
constexpr int kMaxExtent = 1 << 14;       // image width / height limit of the Q15 offsets
constexpr int kMaxRadius = 1 << 15;       // radius limit of the Q14 radius

}  // namespace ceyx_warp

#endif  // CEYX_WARP_FIXED_POINT_H
