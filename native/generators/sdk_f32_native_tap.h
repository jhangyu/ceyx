#ifndef CEYX_SDK_F32_NATIVE_TAP_H
#define CEYX_SDK_F32_NATIVE_TAP_H

// One SDK float32 demosaic tap, total + pixel * weight (RefBilinearRow32,
// dng_reference.cpp, with the reference CPU's NaN operand choice of
// f32_propagate_nan), on uint32 bit patterns. It runs as native float under
// Halide::strict_float when a value guard proves the native result has the
// bits of the integer-emulated sdk_f32_exact.h chain; otherwise it runs that
// emulated chain in a statement-level branch (an update under an RDom
// predicate), so the emulated arithmetic is not executed on the fast path.
//
// Guard (each operand checked on its bit pattern):
//   pixel  +-0, or biased exponent field in [32, 253]  (2^-95 <= |p| < 2^127)
//   weight +0, or a power of two 2^-8 <= weight <= 1    (the SDK's k / 256 with
//          k a power of two: every 2x2 Bayer weight 1, 1/2, 1/4)
//   total  +-0, or biased exponent field in [24, 253]  (2^-103 <= |t| < 2^127)
// Proof. A nonzero product is p with its exponent lowered by 0..8, so it is
// exact (no rounding), normal, finite, 2^-103 <= |p * w| <= |p| < 2^127, and a
// multiple of 2^-126 (its ulp is at least 2^(-103-23)). Because the product is
// exact, a backend that fuses the multiply and add into one FMA (Mali Vulkan
// does, despite strict_float) rounds once, at the add, exactly as the separate
// operations do. A nonzero guarded total is a multiple of its ulp
// 2^(24-150) = 2^-126. The exact sum is then a multiple of 2^-126: zero (+0
// under round to nearest, as f32_add), or of magnitude >= 2^-126 (normal) and
// at most 2 * (2 - 2^-23) * 2^126, the largest finite float. No operand and no
// result is subnormal, infinite or NaN, so flush-to-zero, denormal modes and
// NaN payload rules have no effect; signed zeros follow IEEE in both. A
// correctly rounded (round to nearest even) add, fused or not, gives the SDK's
// bits (on Vulkan the runtime fork declares RTE,
// halide_runtime_fork/ceyx_spirv_strict_float.h). Other weights (X-Trans,
// four-colour k / 256 with k not a power of two) take the emulated branch.

#include <vector>

#include "Halide.h"
#include "sdk_f32_exact.h"

namespace ceyx_f32 {

constexpr uint32_t kNativeTapPixelFieldMinimum = 32;
constexpr uint32_t kNativeTapTotalFieldMinimum = 24;
constexpr uint32_t kNativeTapFieldMaximum = 253;
constexpr uint32_t kNativeTapWeightMinimum = 0x3B800000u;  // 2^-8, the SDK weight 1 / 256
constexpr int kExponentFieldShift = 23;
constexpr uint32_t kExponentFieldMask = 0xFFu;

inline Expr native_tap_operand_in_range(Expr bits, uint32_t field_minimum) {
    Expr field = (bits >> u32(kExponentFieldShift)) & u32(kExponentFieldMask);
    return f32_is_zero(bits) || (field >= u32(field_minimum) && field <= u32(kNativeTapFieldMaximum));
}

// True when the native tap below has the bits of the emulated tap.
inline Expr sdk_f32_native_tap_guard(Expr total, Expr pixel, Expr weight) {
    return native_tap_operand_in_range(total, kNativeTapTotalFieldMinimum) &&
           native_tap_operand_in_range(pixel, kNativeTapPixelFieldMinimum) &&
           (weight == u32(0) || ((weight & u32(kMantissaMask)) == u32(0) && weight >= u32(kNativeTapWeightMinimum) &&
                                 weight <= u32(kOne)));
}

inline Expr sdk_f32_native_tap_value(Expr total, Expr pixel, Expr weight) {
    Expr product = Halide::strict_float(Halide::reinterpret(Halide::Float(32), pixel) *
                                        Halide::reinterpret(Halide::Float(32), weight));
    return Halide::reinterpret(Halide::UInt(32),
                               Halide::strict_float(Halide::reinterpret(Halide::Float(32), total) + product));
}

inline Expr sdk_f32_emulated_tap_value(Expr total, Expr pixel, Expr weight) {
    Expr product = f32_propagate_nan(pixel, weight, f32_mul(pixel, weight));
    return f32_propagate_nan(total, product, f32_add(total, product));
}

// Appends one tap to `accumulator`, a Func of Tuple (total bits uint32,
// emulation pending uint8) whose pure definition is (total, 0): where
// `active`, total becomes total + pixel * weight (pixel, weight: uint32 float
// bits; weight: the host-made real32 of the SDK kernel). Two update stages:
// the native value (or the unchanged total) with the pending flag, then the
// emulated value only under the flag. The guard is evaluated once, on the
// total before the tap. Read the result as accumulator(args)[0]; schedule the
// accumulator per output point (compute_at the output's innermost thread
// loop) so the branch is per thread.
inline void define_sdk_f32_tap(Halide::Func accumulator, const std::vector<Halide::Var>& args, Expr pixel,
                               Expr weight, Expr active) {
    pixel = cast<uint32_t>(pixel);
    weight = cast<uint32_t>(weight);
    std::vector<Expr> point(args.begin(), args.end());
    Expr total = accumulator(point)[0];
    Expr guard = sdk_f32_native_tap_guard(total, pixel, weight);
    accumulator(point) = Halide::Tuple(select(active && guard, sdk_f32_native_tap_value(total, pixel, weight), total),
                                       cast<uint8_t>(active && !guard));
    Halide::RDom emulation(0, 1);
    emulation.where(accumulator(point)[1] != cast<uint8_t>(0));
    // emulation.x is 0: it only ties the update to the predicated domain.
    accumulator(point) = Halide::Tuple(sdk_f32_emulated_tap_value(accumulator(point)[0], pixel, weight) +
                                           cast<uint32_t>(emulation.x),
                                       cast<uint8_t>(0));
}

}  // namespace ceyx_f32

#endif  // CEYX_SDK_F32_NATIVE_TAP_H
