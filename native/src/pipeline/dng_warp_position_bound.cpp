#include "dng_warp_position_bound.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <utility>

#include "dng_warp_sdk_geometry.h"

// Implements the forward error analysis of BOUND_PROOF.md: every value of the
// SDK operation sequence carries an upper bound on its magnitude over the
// whole image and two error bounds against real arithmetic on the SDK's
// real64 inputs, one for the double-f32 fast path and one for the SDK's own
// real64 rounding. The position bound is their sum at sPos.

namespace {

namespace ew = ceyx_exact_warp;

// Error of one double-f32 operation relative to its operand magnitudes
// (|x| + |y| for an add, |x| |y| for a multiply), u = 2^-24: <= 3.01u^2 for
// AccurateDWPlusDW (proof Lemma 4) and <= 9.2u^2 for DWTimesDW1 (Lemma 5),
// taken as 16u^2.
constexpr double kDoubleWordOperationRelativeError = 0x1p-44;
// Relative error of splitting a real64 into hi + lo (<= u^2), taken as 2u^2:
// proof Lemma 2.
constexpr double kDoubleWordInputRelativeError = 0x1p-47;
// Relative error of one round-to-nearest real64 operation.
constexpr double kSdkOperationRelativeError = 0x1p-53;
// Absolute error of one DWTimesDW1 whose high-word product is below 2^-76
// (results near the subnormal range, flushed to zero or not): proof Lemma 5.
// Under the kernel's small-word guard an AccurateDWPlusDW has no such term
// (Lemma 4).
constexpr double kDoubleWordSmallProductError = 0x1p-70;
// The same for one real64 operation (gradual underflow, half the smallest
// subnormal).
constexpr double kSdkSubnormalError = 0x1p-1074;
// Inputs must be zero or inside this magnitude range (proof precondition P2):
// then every input word is zero or >= 2^-98 in magnitude, above the kernel's
// small-word guard 2^-100.
constexpr double kMinimumInputMagnitude = 0x1p-46;
constexpr double kMaximumInputMagnitude = 0x1p60;
// No value or error may exceed this (proof precondition P3): no f32 overflow,
// including the split 4097 * x, and a flushed subnormal operand times any
// value stays below 2^-86.
constexpr double kMaximumIntermediateMagnitude = 0x1p40;
// Covers the rounding of this file's own real64 bound arithmetic.
constexpr double kBoundArithmeticInflation = 1.0 + 0x1p-30;

// One value of the SDK sequence over all pixels and planes.
struct BoundedValue {
    double magnitude = 0.0;        // >= |real value|
    double fast_path_error = 0.0;  // >= |double-f32 value - real value|
    double sdk_error = 0.0;        // >= |SDK real64 value - real value|
};

class ErrorPropagation {
public:
    // A real64 input, read by both paths; `magnitude` >= |input|.
    BoundedValue input(double magnitude) {
        return track({magnitude, magnitude * kDoubleWordInputRelativeError, 0.0});
    }

    BoundedValue add(const BoundedValue& x, const BoundedValue& y) {
        const double magnitude = x.magnitude + y.magnitude;
        const double fast_operands = magnitude + x.fast_path_error + y.fast_path_error;
        return track({magnitude,
                      x.fast_path_error + y.fast_path_error +
                          kDoubleWordOperationRelativeError * fast_operands,
                      x.sdk_error + y.sdk_error +
                          kSdkOperationRelativeError * (magnitude + x.sdk_error + y.sdk_error) +
                          kSdkSubnormalError});
    }

    BoundedValue multiply(const BoundedValue& x, const BoundedValue& y) {
        return track({x.magnitude * y.magnitude,
                      productError(x.magnitude, x.fast_path_error, y.magnitude, y.fast_path_error,
                                   kDoubleWordOperationRelativeError) +
                          kDoubleWordSmallProductError,
                      productError(x.magnitude, x.sdk_error, y.magnitude, y.sdk_error,
                                   kSdkOperationRelativeError) +
                          kSdkSubnormalError});
    }

    // Min_real64 (x, 1.0) of a non-negative x: 1-Lipschitz, done exactly.
    BoundedValue clampToOne(const BoundedValue& x) {
        return {std::min(x.magnitude, 1.0), x.fast_path_error, x.sdk_error};
    }

    bool overflowFree() const { return overflow_free_; }

private:
    static double productError(double x_magnitude, double x_error, double y_magnitude,
                               double y_error, double relative_error) {
        return x_magnitude * y_error + y_magnitude * x_error + x_error * y_error +
               relative_error * (x_magnitude + x_error) * (y_magnitude + y_error);
    }

    BoundedValue track(const BoundedValue& value) {
        // False also for NaN and infinity.
        overflow_free_ = overflow_free_ &&
                         value.magnitude + value.fast_path_error <= kMaximumIntermediateMagnitude &&
                         value.magnitude + value.sdk_error <= kMaximumIntermediateMagnitude;
        return value;
    }

    bool overflow_free_ = true;
};

// Largest and smallest non-zero |value| of one table entry over the image.
struct InputRange {
    double largest = 0.0;
    bool inside_precondition_range = true;

    void include(double value) {
        const double magnitude = std::fabs(value);
        largest = std::max(largest, magnitude);
        // False also for NaN and infinity.
        inside_precondition_range =
            inside_precondition_range &&
            (magnitude == 0.0 ||
             (magnitude >= kMinimumInputMagnitude && magnitude <= kMaximumInputMagnitude));
    }
};

InputRange rangeOf(std::initializer_list<double> values) {
    InputRange range;
    for (double v : values) range.include(v);
    return range;
}

}  // namespace

WarpPositionBound computeWarpPositionBound(const WarpRectilinearParams& params,
                                           const dng_rect& bounds) {
    const SdkWarpGeometry g = buildSdkWarpGeometry(bounds, params);

    // The per-row and per-column table values of buildExactWarpInputs.
    InputRange diff_v, norm_v, scaled_v, sqr_v, twice_sqr_v;
    for (int32 y = bounds.t; y < bounds.b; ++y) {
        const SdkWarpAxisTerms t = sdkWarpRowTerms(g, static_cast<real64>(y));
        diff_v.include(t.diff);
        norm_v.include(t.norm);
        scaled_v.include(t.scaled);
        sqr_v.include(t.sqr);
        twice_sqr_v.include(2.0 * t.sqr);
    }
    InputRange diff_h, norm_h, sqr_h, twice_sqr_h;
    for (int32 x = bounds.l; x < bounds.r; ++x) {
        const SdkWarpAxisTerms t = sdkWarpColumnTerms(g, static_cast<real64>(x));
        diff_h.include(t.diff);
        norm_h.include(t.norm);
        sqr_h.include(t.sqr);
        twice_sqr_h.include(2.0 * t.sqr);
    }

    bool inputs_in_range = true;
    for (const InputRange& range :
         {diff_v, norm_v, scaled_v, sqr_v, twice_sqr_v, diff_h, norm_h, sqr_h, twice_sqr_h,
          rangeOf({g.center_h, g.center_v, g.norm_radius, g.pixel_scale_v_inv})}) {
        inputs_in_range = inputs_in_range && range.inside_precondition_range;
    }

    ErrorPropagation propagation;
    double bound = 0.0;
    for (int plane = 0; plane < ew::kChannels; ++plane) {
        const double* k = g.rad[plane];
        const double kt0 = g.tan[plane][0];
        const double kt1 = g.tan[plane][1];
        inputs_in_range = inputs_in_range &&
                          rangeOf({k[0], k[1], k[2], k[3], kt0, kt1, 2.0 * kt0, 2.0 * kt1})
                              .inside_precondition_range;

        const BoundedValue rr = propagation.clampToOne(
            propagation.add(propagation.input(sqr_v.largest), propagation.input(sqr_h.largest)));
        const auto ratio = [&] {
            return propagation.add(
                propagation.input(std::fabs(k[0])),
                propagation.multiply(
                    rr, propagation.add(
                            propagation.input(std::fabs(k[1])),
                            propagation.multiply(
                                rr, propagation.add(propagation.input(std::fabs(k[2])),
                                                    propagation.multiply(
                                                        rr, propagation.input(std::fabs(k[3]))))))));
        };
        // EvaluateTangential: kt * (rr + 2 * sqr) + ((2 * kt_other * dh) * dv).
        const auto tangential = [&](double kt, const InputRange& twice_sqr, double twice_kt_other) {
            return propagation.add(
                propagation.multiply(propagation.input(std::fabs(kt)),
                                     propagation.add(rr, propagation.input(twice_sqr.largest))),
                propagation.multiply(
                    propagation.multiply(propagation.input(std::fabs(twice_kt_other)),
                                         propagation.input(norm_h.largest)),
                    propagation.input(scaled_v.largest)));
        };

        BoundedValue displacement_h;
        BoundedValue displacement_v;
        if (g.tan_nop) {
            const BoundedValue r = ratio();
            displacement_h = propagation.multiply(propagation.input(diff_h.largest), r);
            displacement_v = propagation.multiply(propagation.input(diff_v.largest), r);
        } else {
            const BoundedValue radius = propagation.input(g.norm_radius);
            const BoundedValue scale_v_inv = propagation.input(g.pixel_scale_v_inv);
            const BoundedValue tan_v = tangential(kt0, twice_sqr_v, 2.0 * kt1);
            const BoundedValue tan_h = tangential(kt1, twice_sqr_h, 2.0 * kt0);
            if (g.rad_nop) {
                displacement_h = propagation.add(propagation.input(diff_h.largest),
                                                 propagation.multiply(radius, tan_h));
                displacement_v = propagation.add(
                    propagation.input(diff_v.largest),
                    propagation.multiply(propagation.multiply(radius, tan_v), scale_v_inv));
            } else {
                const BoundedValue r = ratio();
                displacement_h = propagation.multiply(
                    radius, propagation.add(propagation.multiply(propagation.input(norm_h.largest), r),
                                            tan_h));
                displacement_v = propagation.multiply(
                    radius,
                    propagation.add(propagation.multiply(propagation.input(norm_v.largest), r),
                                    propagation.multiply(tan_v, scale_v_inv)));
            }
        }
        for (const auto& [center, displacement] :
             {std::pair{g.center_h, displacement_h}, std::pair{g.center_v, displacement_v}}) {
            const BoundedValue position =
                propagation.add(propagation.input(std::fabs(center)), displacement);
            bound = std::max(bound, position.fast_path_error + position.sdk_error);
        }
    }

    WarpPositionBound result;
    const double inflated = bound * kBoundArithmeticInflation;
    float rounded_up = static_cast<float>(inflated);
    if (static_cast<double>(rounded_up) < inflated) rounded_up = std::nextafter(rounded_up, INFINITY);
    result.bound_in_pixels = rounded_up;
    result.fast_path_allowed =
        inputs_in_range && propagation.overflowFree() && std::isfinite(rounded_up);
    return result;
}
