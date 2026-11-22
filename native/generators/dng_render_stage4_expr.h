#ifndef CEYX_DNG_RENDER_STAGE4_EXPR_H
#define CEYX_DNG_RENDER_STAGE4_EXPR_H

// Stage-4 render arithmetic, shared by every generator that renders a
// camera-space RGB triple to display-referred 8-bit.
//
// WHY THIS HEADER EXISTS
// ----------------------
// The fused Bayer-demosaic+render kernel needs byte-for-byte the same colour
// arithmetic as DngRenderStage4, differing in exactly one thing: where the
// camera-space RGB triple comes from. In the two-stage pipeline it is read
// from a materialised Stage-3 buffer; in the fused kernel it is produced
// on-chip by the demosaic, and never materialised at all.
//
// The alternative was to copy ~420 lines of colour arithmetic into a second
// generator. That is the duplicated path the project's standing rule forbids:
// a future colour-science fix would land in one copy and silently not the
// other, and nothing in this tree would detect the divergence -- there is no
// cross-generator equivalence test. So the arithmetic lives here once.
//
// PROVENANCE
// ----------
// This header is hand-maintained and is the source of the Stage-4 expression:
// DngRenderGenerator.cpp includes it. The extractor that first sliced the body
// out of that generator is retired. The slice applied exactly five
// substitutions (two source extents and three sample reads).
//
// A behaviour-preserving edit must leave the SHA-256 of the emitted
// dng_render_stage4.a archive unchanged; that SHA is the check. A change that
// moves it should be intentional, and the author should be able to say why.
//
// THE SEAM, and the only thing a caller varies
// ---------------------------------------------
//   sample(sx, sy, channel) -> Expr    the camera-space value at an UNORIENTED
//                                      source coordinate. Returns the raw
//                                      stored value; this function applies
//                                      src_scale itself, so both callers scale
//                                      identically.
//   src_extent_0 / src_extent_1        the unoriented source extents used to
//                                      clamp the orientation-permuted read.
//   source_pixel                       uint16 (default) or float32. float32:
//                                      `sample` returns the float value (or
//                                      its uint32 bits), read unscaled, and
//                                      the first block (white clip, camera
//                                      matrix, pin) is the SDK-form emulated
//                                      real32 of
//                                      build_sdk_float_camera_to_rgb_pinned;
//                                      the rest of the body is shared.
//
// Everything else is a straight pass-through of the generator's own Inputs.
//
// WHAT IS DELIBERATELY *NOT* IN HERE
// -----------------------------------
// Buffer layout (interleaved vs dense-planar), the `dst` assignment, the
// scheduling directives, and the backend predicate all stay in the generators.
// That is not an oversight: those ARE backend-dependent, while everything in
// this file is not -- the extracted range contains no get_target() call and no
// layout decision, which is precisely why one header can serve both backend
// families without a platform branch.

#include <sstream>

#include "Halide.h"
#include "sdk_f32_exact.h"
#include "sdk_f64_exact.h"
#include "stage4_packed_colour_table_layout.h"

namespace ceyx {

// The pixel types a Stage-4 source may have: the uint16 Stage 3 of an
// 8/16-bit DNG, or the float32 Stage 3 of a float or uint32 DNG (the SDK
// keeps the Stage 2 type through Stage 3, dng_negative.cpp:4189-4192).
inline void require_stage4_source_pixel(const Halide::Type &pixel) {
    if (pixel != Halide::UInt(16) && pixel != Halide::Float(32)) {
        std::ostringstream message;
        message << "Stage-4 source pixel must be uint16 or float32, got " << pixel;
        throw Halide::CompileError(message.str());
    }
}

// The first block of the SDK render, RefBaselineABCtoRGB
// (dng_reference.cpp:1322-1367), on a float32 Stage 3, in the SDK's own form:
//   A = Min_real32 (A, clipA)                      (and B, C)
//   r = m00 * A + m01 * B + m02 * C                (and g, b)
//   r = Pin_real32 (0.0f, r, 1.0f)
// The SDK reads a float Stage 3 unscaled (render task source type ttFloat,
// dng_render.cpp:796). Every operation is the integer-emulated real32 of
// sdk_f32_exact.h, so NaN (Min -> camera white, Pin -> 1), +-inf and
// subnormals give the SDK's value on every backend: a native GPU min may
// return either operand for NaN and a native multiply may flush subnormals
// (Metal does). `sample_bits[i]` are the float bit patterns (uint32) of the
// three source channels. Returns the pinned [0, 1] triple as native floats,
// which the shared colour body continues from exactly as the uint16 path does
// from its clamp. Every emulated value is bound to a Let (rule of
// f32_to_u16_sdk_store_range): the target is strict_float, and the strict
// lowering of an unbound emulated DAG expands it.
template <typename BufferInput1D, typename BufferInput2D>
void build_sdk_float_camera_to_rgb_pinned(const Halide::Expr sample_bits[3],
                                          BufferInput1D &camera_white,
                                          BufferInput2D &camera_to_rgb,
                                          Halide::Expr pinned[3]) {
    using Halide::Expr;
    using Halide::UInt;
    ceyx_f64::HalideOps ops;
    auto bits_of = [&](const Expr &value) { return ops.bind(Halide::reinterpret(UInt(32), value)); };
    Expr clipped[3];
    for (int channel = 0; channel < 3; ++channel) {
        clipped[channel] = ops.bind(ceyx_f32::f32_min_sdk(ops.bind(sample_bits[channel]),
                                                          bits_of(camera_white(channel))));
    }
    const Expr zero = ceyx_f32::u32(0);
    const Expr one = ceyx_f32::u32(ceyx_f32::kOne);
    for (int row = 0; row < 3; ++row) {
        // camera_to_rgb is [col, row]: (0, row) multiplies A, (1, row) B, (2, row) C.
        Expr product_a = ops.bind(ceyx_f32::f32_mul(bits_of(camera_to_rgb(0, row)), clipped[0]));
        Expr product_b = ops.bind(ceyx_f32::f32_mul(bits_of(camera_to_rgb(1, row)), clipped[1]));
        Expr product_c = ops.bind(ceyx_f32::f32_mul(bits_of(camera_to_rgb(2, row)), clipped[2]));
        Expr sum = ops.bind(ceyx_f32::f32_add(ops.bind(ceyx_f32::f32_add(product_a, product_b)), product_c));
        Expr value = ops.bind(ceyx_f32::f32_pin_sdk(zero, sum, one));
        Expr wrapped = value;
        for (auto it = ops.lets.rbegin(); it != ops.lets.rend(); ++it) {
            wrapped = Halide::Internal::Let::make(it->first, it->second, wrapped);
        }
        pinned[row] = Halide::reinterpret(Halide::Float(32), wrapped);
    }
}

// numerator - quotient * denominator, exactly, for a quotient within a few
// ulp of numerator / denominator: the product is split into an exact sum
// p + error (Dekker, splitter 2^12 + 1), and numerator - p is exact because p
// is within a factor of two of the numerator (Sterbenz). Every operation is
// one IEEE operation only under the strict_float target (see
// divide_correctly_rounded).
inline Halide::Expr exact_division_residual(const Halide::Expr &numerator,
                                            const Halide::Expr &quotient,
                                            const Halide::Expr &denominator) {
    using Halide::Expr;
    const float dekker_splitter = 4097.0f;
    auto split = [&](const Expr &value, Expr &high, Expr &low) {
        Expr scaled = value * dekker_splitter;
        high = scaled - (scaled - value);
        low = value - high;
    };
    Expr product = quotient * denominator;
    Expr quotient_high, quotient_low, denominator_high, denominator_low;
    split(quotient, quotient_high, quotient_low);
    split(denominator, denominator_high, denominator_low);
    Expr product_error = ((quotient_high * denominator_high - product) +
                          quotient_high * denominator_low + quotient_low * denominator_high) +
                         quotient_low * denominator_low;
    return (numerator - product) - product_error;
}

// numerator / denominator correctly rounded (IEEE binary32, to nearest even),
// the SDK's real32 division, on every backend. One hardware division, the
// reciprocal, is only an approximation: Vulkan OpFDiv may be 2.5 ulp off
// (Metal with fast math off is correctly rounded). The seed
// numerator * reciprocal and one correction step bring the quotient within
// one ulp; the exact residual at the midpoint toward the true quotient then
// decides between the quotient and that neighbour (a binary32 quotient is
// never exactly a midpoint, so there is no tie). The result is the correctly
// rounded quotient whatever the reciprocal's error, so Metal and Vulkan agree.
// Exhaustive check with the reciprocal up to 3 ulp off: every numerator
// significand against 44 denominators, 0 mismatches
// (docs/logs/2026-11-21/stage4-exact/stage4-exact-opus.md).
// REQUIRES the strict_float target (GPU_STRICT_FLOAT_AOT_TARGET,
// native/cmake/halide_aot.cmake): without it Halide's simplifier deletes the
// Dekker terms (c - (c - x) -> x) and the result is no longer exact.
// The residual test runs with a positive denominator.
// This form REQUIRES a denominator that is never negative (NaN and +0 are not
// negative) and never -0.0 (divide_correctly_rounded maps -0.0 to +0.0, this
// form would return the opposite-signed infinity); a caller that proves that skips the sign normalisation of
// divide_correctly_rounded, which is the same division otherwise.
inline Halide::Expr divide_by_positive_correctly_rounded(const Halide::Expr &numerator,
                                                         const Halide::Expr &denominator) {
    using Halide::Expr;
    using Halide::select;
    Expr reciprocal = 1.0f / denominator;
    Expr seed = numerator * reciprocal;
    Expr corrected = seed + exact_division_residual(numerator, seed, denominator) * reciprocal;
    Expr residual = exact_division_residual(numerator, corrected, denominator);
    Expr true_quotient_above = residual > 0.0f;
    // One representable step toward the true quotient: the bit pattern moves
    // by one in magnitude, away from zero when the quotient's sign and the
    // direction agree.
    Expr corrected_bits = Halide::reinterpret<int32_t>(corrected);
    Expr step_direction = select(true_quotient_above, 1, -1) * select(corrected_bits >= 0, 1, -1);
    Expr neighbour = Halide::reinterpret<float>(corrected_bits + step_direction);
    Expr midpoint_residual = residual - ((neighbour - corrected) * 0.5f) * denominator;
    Expr take_neighbour = (true_quotient_above && midpoint_residual > 0.0f) ||
                          (!true_quotient_above && midpoint_residual < 0.0f);
    return select(take_neighbour, neighbour, corrected);
}

// Any-sign denominator: its sign is moved to the numerator (exact), then the
// positive-denominator division runs.
inline Halide::Expr divide_correctly_rounded(const Halide::Expr &numerator_in,
                                             const Halide::Expr &denominator_in) {
    using Halide::Expr;
    using Halide::select;
    Expr numerator = select(denominator_in < 0.0f, numerator_in * -1.0f, numerator_in);
    return divide_by_positive_correctly_rounded(numerator, Halide::abs(denominator_in));
}

// Builds the display-referred R, G and B as THREE PLAIN uint8 Exprs.
//
// WHY THIS FORM EXISTS, AND WHY IT IS THE PRIMARY ONE
// -----------------------------------------------------------------------
// The Tuple-returning entry below (build_dng_render_stage4_rgb) was the only
// form until 2026-09-20, and a caller that consumes its Tuple BY INDEX at
// several coordinates per output pixel is miscompiled on the Vulkan driver
// this project targets. That is the D2 defect, already recorded in
// ceyx_yuv420_write.h:69-84, where the SPLIT Stage-4 family hit it and was
// fixed by taking channels un-Tupled.
//
// The fused Bayer yuv420 kernel then walked into the identical trap: it called
// the Tuple form and the plane write evaluated the channels at FIVE
// coordinates per output pixel (one luma + four chroma). MEASURED on device,
// two independent reproductions:
// max|delta| up to 137 on 12-14% of every plane against the two-stage arm, and
// against a host-computed forward control. Metal was byte-perfect throughout,
// which is exactly why a host-only gate could not see it.
//
// So the colour body now ends HERE, in three separate Exprs, and the Tuple is
// constructed only by the wrapper below for the callers that genuinely want a
// Tuple Func. THE ARITHMETIC IS NOT DUPLICATED: there is one body, and the two
// entry points differ only in how they hand back the last three values.
//
// Templated for the same reason the wrapper is -- see its comment.
// The colour tables (curves and hue/saturation maps) arrive as the float
// pairs of stage4_packed_colour_table_layout.h, the one layout every
// Stage-4 kernel reads.
template <typename SampleFn, typename BufferInput1D, typename BufferInput2D,
          typename PackedInput1D, typename ScalarInput>
void build_dng_render_stage4_rgb8_exprs(
    Halide::Var x, Halide::Var y,
    SampleFn sample,
    Halide::Expr src_extent_0,
    Halide::Expr src_extent_1,
    Halide::Expr src_scale,
    Halide::Expr orient_a_x, Halide::Expr orient_b_x, Halide::Expr orient_c_x,
    Halide::Expr orient_a_y, Halide::Expr orient_b_y, Halide::Expr orient_c_y,
    PackedInput1D& exp_ramp,
    PackedInput1D& tone_curve,
    PackedInput1D& encode_gamma,
    BufferInput1D& camera_white,
    BufferInput2D& camera_to_rgb,
    BufferInput2D& rgb_to_final,
    PackedInput1D& huesat_table,
    PackedInput1D& huesat_encode,
    PackedInput1D& huesat_decode,
    ScalarInput& huesat_hue_div,
    ScalarInput& huesat_sat_div,
    ScalarInput& huesat_val_div,
    ScalarInput& huesat_has_table,
    ScalarInput& huesat_has_encoding,
    PackedInput1D& look_table,
    PackedInput1D& look_encode,
    PackedInput1D& look_decode,
    ScalarInput& look_hue_div,
    ScalarInput& look_sat_div,
    ScalarInput& look_val_div,
    ScalarInput& look_has_table,
    ScalarInput& look_has_encoding,
    Halide::Expr& out_encoded_r, Halide::Expr& out_encoded_g,
    Halide::Expr& out_encoded_b,
    const Halide::Type &source_pixel = Halide::UInt(16)) {
    using namespace Halide;
    require_stage4_source_pixel(source_pixel);

    // Every host binds each packed colour table from element 0
    // (dng_render_halide.cpp table_view). Stating that origin removes one
    // kernel argument per table and its subtraction from every lookup:
    // Halide 22 keeps all kernel arguments live for the whole kernel, and on
    // Mali the extra registers spilled to the per-thread stack, which sets the
    // size of the device-wide stack pool kept until device release.
    for (PackedInput1D* table : {&exp_ramp, &tone_curve, &encode_gamma, &huesat_table,
                                 &huesat_encode, &huesat_decode, &look_table, &look_encode,
                                 &look_decode}) {
        table->dim(0).set_min(0);
    }

// ---- BEGIN Stage-4 colour body (hand-maintained, see PROVENANCE above) -----
        // Fused EXIF orientation: permute the OUTPUT coordinate back to the
        // unoriented coordinate before any pixel math runs. Every arithmetic
        // expression below is untouched, so the fused result is a pure index
        // permutation of the unfused one -> byte-exact by construction.
        // Table mirrors native/tests/oracle/ceyx_orient_oracle.cpp exactly.
        //   1: (x, y)              5: (y, x)
        //   2: (W-1-x, y)          6: (y, H-1-x)
        //   3: (W-1-x, H-1-y)      7: (W-1-y, H-1-x)
        //   4: (x, H-1-y)          8: (W-1-y, x)
        // Cases 5-8 transpose, so the caller sizes dst as (H, W).
        //
        // AFFINE FORM. The kernel decides NOTHING about orientation. The
        // host computes six int32 coefficients with ceyx_orient_affine_coeffs()
        // (native/include/ceyx_orient.h) and the kernel evaluates one integer
        // multiply-add per axis. There is deliberately no select, no boolean,
        // no cast-from-bool and no comparison against an orientation value
        // anywhere below; the unoriented extents are folded into the c terms on
        // the host, so no extent scalar reaches the kernel either.
        // Two earlier IN-KERNEL formulations mis-lowered on Adreno 750 / Vulkan
        // while their CPU controls were 8/8 correct on the same text:
        //   First formulation: 8-way equality chain of
        //     selects -- asked 4,5,6 it produced the image for 3, asked 8 it
        //     produced 7, byte-exactly. Suspected CSE collapse across select
        //     arms sharing a value expression.
        //   Second formulation: branch-free three-flag form
        //     -- 30/40 byte-compares mismatched; every orientation with at
        //     least one flag set behaved as if more flags were set, and only
        //     the all-clear and all-set cases survived. Consistent with the
        //     bool-to-int conversion lowering to selects internally.
        // DO NOT re-land either form on any backend, and do not reintroduce an
        // orientation scalar here: the branch belongs on the host.
        Expr ux = orient_a_x * x + orient_b_x * y + orient_c_x;
        Expr uy = orient_a_y * x + orient_b_y * y + orient_c_y;
        // ---- end fused orientation permutation ----
        Expr sx = clamp(ux, 0, src_extent_0 - 1);
        Expr sy = clamp(uy, 0, src_extent_1 - 1);
        Expr p_r0, p_g0, p_b0;
        if (source_pixel == Float(32)) {
            // The SDK reads a float Stage 3 unscaled, so src_scale is not
            // applied (the host passes 1.0f, one argument list for both types).
            // ponytail: a host passing another scale is not detected here.
            Expr sample_bits[3], pinned[3];
            for (int channel = 0; channel < 3; ++channel) {
                Expr value = sample(sx, sy, channel);
                sample_bits[channel] = value.type().is_float() ? reinterpret(UInt(32), value)
                                                               : cast<uint32_t>(value);
            }
            build_sdk_float_camera_to_rgb_pinned(sample_bits, camera_white, camera_to_rgb, pinned);
            p_r0 = pinned[0];
            p_g0 = pinned[1];
            p_b0 = pinned[2];
        } else {
            Expr s_r = cast<float>(sample(sx, sy, 0)) * src_scale;
            Expr s_g = cast<float>(sample(sx, sy, 1)) * src_scale;
            Expr s_b = cast<float>(sample(sx, sy, 2)) * src_scale;

            Expr wb_r = min(s_r, camera_white(0));
            Expr wb_g = min(s_g, camera_white(1));
            Expr wb_b = min(s_b, camera_white(2));

            Expr p_r0_rg = wb_r * camera_to_rgb(0, 0) + wb_g * camera_to_rgb(1, 0);
            Expr p_g0_rg = wb_r * camera_to_rgb(0, 1) + wb_g * camera_to_rgb(1, 1);
            Expr p_b0_rg = wb_r * camera_to_rgb(0, 2) + wb_g * camera_to_rgb(1, 2);
            Expr p_r0_sum = p_r0_rg + wb_b * camera_to_rgb(2, 0);
            Expr p_g0_sum = p_g0_rg + wb_b * camera_to_rgb(2, 1);
            Expr p_b0_sum = p_b0_rg + wb_b * camera_to_rgb(2, 2);
            p_r0 = clamp(p_r0_sum, 0.0f, 1.0f);
            p_g0 = clamp(p_g0_sum, 0.0f, 1.0f);
            p_b0 = clamp(p_b0_sum, 0.0f, 1.0f);
        }

        Expr abc_r = p_r0;
        Expr abc_g = p_g0;
        Expr abc_b = p_b0;

        auto table_interp = [&](const auto& table, Expr v) {
            return stage4_colour_table_layout::interpolate_packed_curve(table, v);
        };

        // inputs_non_negative: the caller proves r, g and b are never below 0
        // (clamped to [0,1]), so v > mn >= 0 wherever gap > 0 and the
        // saturation denominator needs no sign normalisation. The hue
        // denominator gap_den is positive for every input.
        auto rgb_to_hsv = [&](Expr r, Expr g, Expr b, Expr& h, Expr& s, Expr& v,
                              bool inputs_non_negative) {
            v = max(r, max(g, b));
            Expr mn = min(r, min(g, b));
            Expr gap = v - mn;

            // One division per pixel: the numerator of the case that is used
            // is chosen first (the SDK divides only in that case), so every
            // case keeps exactly its own operations.
            Expr gap_den = select(gap > 0.0f, gap, 1.0f);
            Expr hue_numerator = select(r == v, g - b,
                                        g == v, b - r,
                                                r - g);
            Expr hue_quotient = divide_by_positive_correctly_rounded(hue_numerator, gap_den);
            Expr h_r_fix = select(hue_quotient < 0.0f, hue_quotient + 6.0f, hue_quotient);

            h = select(gap > 0.0f,
                       select(r == v, h_r_fix,
                              g == v, 2.0f + hue_quotient,
                                      4.0f + hue_quotient),
                       0.0f);
            Expr saturation_denominator = select(gap > 0.0f, v, 1.0f);
            Expr saturation_quotient = inputs_non_negative
                                           ? divide_by_positive_correctly_rounded(gap, saturation_denominator)
                                           : divide_correctly_rounded(gap, saturation_denominator);
            s = select(gap > 0.0f, saturation_quotient, 0.0f);
        };

        auto hsv_to_rgb = [&](Expr h, Expr s, Expr v, Expr& r, Expr& g, Expr& b) {
            Expr use_sat = s > 0.0f;
            Expr hh = select(h < 0.0f, h + 6.0f, h);
            hh = select(hh >= 6.0f, hh - 6.0f, hh);
            Expr i = cast<int>(hh);
            Expr f = hh - cast<float>(i);
            Expr p = v * (1.0f - s);
            Expr q = v * (1.0f - s * f);
            Expr t = v * (1.0f - s * (1.0f - f));
            Expr cc = clamp(i, 0, 5);

            Expr r_hsv = select(cc == 0, v,
                                cc == 1, q,
                                cc == 2, p,
                                cc == 3, p,
                                cc == 4, t,
                                         v);
            Expr g_hsv = select(cc == 0, t,
                                cc == 1, v,
                                cc == 2, v,
                                cc == 3, q,
                                cc == 4, p,
                                         p);
            Expr b_hsv = select(cc == 0, p,
                                cc == 1, p,
                                cc == 2, t,
                                cc == 3, v,
                                cc == 4, v,
                                         q);

            // Match DNG SDK semantics: if saturation is non-positive, emit gray.
            r = select(use_sat, r_hsv, v);
            g = select(use_sat, g_hsv, v);
            b = select(use_sat, b_hsv, v);
        };

        auto sample_hsv_map = [&](const auto& table,
                                  const auto& encode_table,
                                  const auto& decode_table,
                                  Expr hue_div,
                                  Expr sat_div,
                                  Expr val_div,
                                  Expr has_table,
                                  Expr has_encoding,
                                  Expr r,
                                  Expr g,
                                  Expr b,
                                  Expr& out_r,
                                  Expr& out_g,
                                  Expr& out_b,
                                  bool inputs_non_negative) {
            Expr h, s, v;
            rgb_to_hsv(r, g, b, h, s, v, inputs_non_negative);

            // select() is not short-circuit in Halide; always keep dimensions valid.
            Expr hue_div_safe = max(hue_div, 2);
            Expr sat_div_safe = max(sat_div, 2);
            Expr val_div_safe = max(val_div, 1);

            Expr hue_scale = cast<float>(hue_div_safe) * (1.0f / 6.0f);
            Expr sat_scale = cast<float>(sat_div_safe - 1);
            Expr val_scale = cast<float>(val_div_safe - 1);
            Expr max_hue_index0 = hue_div_safe - 1;
            Expr max_sat_index0 = sat_div_safe - 2;
            Expr max_val_index0 = val_div_safe - 2;
            Expr hue_step = sat_div_safe;
            Expr val_step = hue_div_safe * sat_div_safe;

            Expr v_encoded0 = v;
            Expr use_encode = (has_encoding != 0) && (val_div_safe >= 2);
            // select() evaluates both arms, so an unused encode or decode curve
            // would still be read at each pixel's own value: scattered GPU reads
            // (about 50 ms of a 60 MP Stage4 on Mali). Its index is pinned to 0
            // when the curve is unused; when it is used, the index is unchanged.
            Expr v_encoded = select(use_encode, table_interp(encode_table, select(use_encode, v, 0.0f)), v_encoded0);

            Expr h_scaled = h * hue_scale;
            Expr s_scaled = s * sat_scale;
            Expr v_scaled = v_encoded * val_scale;

            Expr h_index0_raw = cast<int>(floor(h_scaled));
            Expr s_index0 = clamp(cast<int>(floor(s_scaled)), 0, cast<int>(max_sat_index0));
            Expr v_index0 = clamp(cast<int>(floor(v_scaled)), 0, cast<int>(max_val_index0));

            Expr h_index0 = clamp(h_index0_raw, 0, cast<int>(max_hue_index0));
            Expr h_index1 = select(h_index0_raw >= max_hue_index0, 0, h_index0 + 1);

            Expr h_fract1 = h_scaled - cast<float>(h_index0);
            Expr s_fract1 = s_scaled - cast<float>(s_index0);
            Expr v_fract1 = v_scaled - cast<float>(v_index0);
            Expr h_fract0 = 1.0f - h_fract1;
            Expr s_fract0 = 1.0f - s_fract1;
            Expr v_fract0 = 1.0f - v_fract1;

            Expr node_count = stage4_colour_table_layout::hue_saturation_node_count(table);
            auto tval = [&](Expr idx, int comp) {
                return stage4_colour_table_layout::hue_saturation_node_component(
                    table, clamp(cast<int>(idx), 0, node_count - 1), comp);
            };

            Expr base3d00 = v_index0 * val_step + h_index0 * hue_step + s_index0;
            Expr base3d01 = v_index0 * val_step + h_index1 * hue_step + s_index0;
            Expr base3d10 = base3d00 + val_step;
            Expr base3d11 = base3d01 + val_step;

            auto lerp_hv = [&](int comp, Expr off) {
                return v_fract0 * (h_fract0 * tval(base3d00 + off, comp) + h_fract1 * tval(base3d01 + off, comp)) +
                       v_fract1 * (h_fract0 * tval(base3d10 + off, comp) + h_fract1 * tval(base3d11 + off, comp));
            };

            Expr hue_shift0_3d = lerp_hv(0, 0);
            Expr sat_scale0_3d = lerp_hv(1, 0);
            Expr val_scale0_3d = lerp_hv(2, 0);
            Expr hue_shift1_3d = lerp_hv(0, 1);
            Expr sat_scale1_3d = lerp_hv(1, 1);
            Expr val_scale1_3d = lerp_hv(2, 1);

            Expr hue_shift_3d = s_fract0 * hue_shift0_3d + s_fract1 * hue_shift1_3d;
            Expr sat_scale_3d = s_fract0 * sat_scale0_3d + s_fract1 * sat_scale1_3d;
            Expr val_scale_3d = s_fract0 * val_scale0_3d + s_fract1 * val_scale1_3d;

            Expr hue_shift = hue_shift_3d;
            Expr sat_mult = sat_scale_3d;
            Expr val_mult = val_scale_3d;

            Expr hh = h + hue_shift * (6.0f / 360.0f);
            Expr ss = min(s * sat_mult, 1.0f);
            Expr ve = clamp(v_encoded * val_mult, 0.0f, 1.0f);
            Expr vv = select(use_encode, table_interp(decode_table, select(use_encode, ve, 0.0f)), ve);

            Expr rr, gg, bb;
            hsv_to_rgb(hh, ss, vv, rr, gg, bb);

            out_r = select(has_table != 0, rr, r);
            out_g = select(has_table != 0, gg, g);
            out_b = select(has_table != 0, bb, b);
        };

        Expr p_r1, p_g1, p_b1;
        sample_hsv_map(huesat_table,
                       huesat_encode,
                       huesat_decode,
                       huesat_hue_div,
                       huesat_sat_div,
                       huesat_val_div,
                       huesat_has_table,
                       huesat_has_encoding,
                       abc_r,
                       abc_g,
                       abc_b,
                       p_r1,
                       p_g1,
                       p_b1,
                       true);  // abc_* are clamped to [0,1] above

        Expr e_r = table_interp(exp_ramp, p_r1);
        Expr e_g = table_interp(exp_ramp, p_g1);
        Expr e_b = table_interp(exp_ramp, p_b1);

        Expr p_r2, p_g2, p_b2;
        sample_hsv_map(look_table,
                       look_encode,
                       look_decode,
                       look_hue_div,
                       look_sat_div,
                       look_val_div,
                       look_has_table,
                       look_has_encoding,
                       e_r,
                       e_g,
                       e_b,
                       p_r2,
                       p_g2,
                       p_b2,
                       false);  // exposure-ramp outputs: sign not provable

        auto rgb_tone = [&](Expr r, Expr g, Expr b, Expr& rr, Expr& gg, Expr& bb) {
            Expr tr = table_interp(tone_curve, r);
            Expr tg = table_interp(tone_curve, g);
            Expr tb = table_interp(tone_curve, b);

            // SDK RGBTone: in each ordering case one channel is interpolated
            // between the tone values of the other two,
            //   base + ((top - base) * numerator / denominator),
            // and the other two channels are tone values. Only the case that
            // is used divides, so its base, top, numerator and denominator are
            // chosen first and there is one division per pixel; each case keeps
            // exactly its own operations. Every denominator is positive in its
            // own case; case 4 (no interpolation) divides by 1 and is unused.
            //   1: r >= g > b   g = tb + (tr - tb) * (g - b) / (r - b)
            //   2: b > r >= g   r = tg + (tb - tg) * (r - g) / (b - g)
            //   3: r >= b > g   b = tg + (tr - tg) * (b - g) / (r - g)
            //   5: g > r >= b   r = tb + (tg - tb) * (r - b) / (g - b)
            //   6: b > g > r    g = tr + (tb - tr) * (g - r) / (b - r)
            //   7: g >= b > r   b = tr + (tg - tr) * (b - r) / (g - r)
            Expr c1 = (r >= g) && (g > b);
            Expr c2 = (r >= g) && !(g > b) && (b > r);
            Expr c3 = (r >= g) && !(g > b) && !(b > r) && (b > g);
            Expr c4 = (r >= g) && !(g > b) && !(b > r) && !(b > g);
            Expr c5 = !(r >= g) && (r >= b);
            Expr c6 = !(r >= g) && !(r >= b) && (b > g);

            Expr base = select(c1, tb, c2, tg, c3, tg, c4, tg, c5, tb, c6, tr, tr);
            Expr top = select(c1, tr, c2, tb, c3, tr, c4, tg, c5, tg, c6, tb, tg);
            Expr numerator = select(c1, g - b, c2, r - g, c3, b - g, c4, 0.0f, c5, r - b, c6, g - r, b - r);
            Expr denominator = select(c1, r - b, c2, b - g, c3, r - g, c4, 1.0f, c5, g - b, c6, b - r, g - r);
            // Each case's denominator is positive in its own case (above), and
            // the default arm is case 7.
            Expr interpolated = base + divide_by_positive_correctly_rounded((top - base) * numerator, denominator);

            rr = select(c2 || c5, interpolated, tr);
            gg = select(c1 || c6, interpolated, tg);
            bb = select(c3 || !(c1 || c2 || c4 || c5 || c6), interpolated,
                        c4, tg,
                            tb);
        };

        Expr t_r, t_g, t_b;
        rgb_tone(p_r2, p_g2, p_b2, t_r, t_g, t_b);

        // Keep accumulation order deterministic at the matrix stage.
        Expr tone_r = t_r;
        Expr tone_g = t_g;
        Expr tone_b = t_b;
        Expr f_r_rg = tone_r * rgb_to_final(0, 0) + tone_g * rgb_to_final(1, 0);
        Expr f_g_rg = tone_r * rgb_to_final(0, 1) + tone_g * rgb_to_final(1, 1);
        Expr f_b_rg = tone_r * rgb_to_final(0, 2) + tone_g * rgb_to_final(1, 2);
        Expr f_r_sum = f_r_rg + tone_b * rgb_to_final(2, 0);
        Expr f_g_sum = f_g_rg + tone_b * rgb_to_final(2, 1);
        Expr f_b_sum = f_b_rg + tone_b * rgb_to_final(2, 2);

        // No clamp here: interpolate_packed_curve clamps its input to [0,1].
        auto encode8 = [&](Expr v) {
            Expr g = table_interp(encode_gamma, v);
            return clamp(g * 255.0f + 0.5f, 0.0f, 255.0f);
        };

        // Root-cause fix. The three values
        // leave as the CLAMPED FLOAT and each caller performs its OWN birth
        // cast. They are deliberately not born here, and that is the point.
        //
        // WHY THE BIRTH MOVED OUT TO THE CALLERS
        // ---------------------------------------
        // This function used to end in cast<uint8_t>(...), so every consumer
        // inherited a uint8 birth. For the RGBA8 consumers that is correct and
        // harmless: the value goes straight into a uint8 store and is never an
        // arithmetic operand. For the yuv420 consumer it is the defect -- the
        // channel is immediately widened again and multiplied by coefficients
        // up to 19235, so an 8-bit birth sits in the middle of wide integer
        // arithmetic. That is exactly what type rule (a) (304e3abd) forbids on
        // the yuv420 path, and this file was violating it while the fused
        // yuv420 class's own header claimed compliance.
        //
        // THE SPLIT STAGE-4 FAMILY ALREADY FIXED THIS and shipped it:
        // build_dng_render_stage4_split_rgb8 (dng_render_stage4_split_expr.h) emits
        // cast<int32_t>(encode8(...)) with this same value-identity argument,
        // and that family's yuv420 arm is byte-exact against the host-forward
        // control on device. The FUSED family never received the port. This
        // change is that port, so the two families now agree; it is a
        // conformance fix across arms, NOT a platform guard -- both backends
        // emit the identical shape.
        //
        // MEASURED, not argued (on a Vulkan device): the fused colour tree is CORRECT on Vulkan evaluated
        // once per pixel (Y12 M_rgb max_abs <= 1), and the plane arithmetic is
        // CORRECT on Vulkan when fed from a materialised buffer (Y12 M_B
        // diff_bytes = 0). Only the combination is wrong, and the uint8 birth
        // is the one documented structural difference between the arm that
        // works and the arm that does not.
        //
        // VALUE-IDENTITY, which is why this cannot move an output byte:
        // encode8 already clamps to [0.0f, 255.0f], so its result is
        // non-negative and in range for both conversions, and cast<uint8_t>
        // and cast<int32_t> return the same integer for every input. The RGBA8
        // wrapper below re-narrows with cast<uint8_t> at its own store,
        // reproducing this function's previous emission exactly -- asserted
        // mechanically by the unchanged dng_render_stage4.a and
        // raw_bayer_fused_render.a archive hashes, never assumed.
        out_encoded_r = encode8(f_r_sum);
        out_encoded_g = encode8(f_g_sum);
        out_encoded_b = encode8(f_b_sum);
// ---- END Stage-4 colour body ------------------------------------------------
}

// Builds `rendered_rgb(x, y)` as a Tuple of three uint8_t.
//
// THE ORIGINAL ENTRY POINT, unchanged for every existing caller. It is now a
// thin wrapper over the Expr form above: same arithmetic, same expressions,
// the Tuple simply constructed one level out. Callers that want a Tuple Func
// (the RGBA8 Stage-4 kernels and the fused RGBA8 kernel) keep calling this and
// must emit byte-identical archives -- dng_render_stage4.a and
// raw_bayer_fused_render.a are pinned gate artifacts.
//
// DO NOT call this from a yuv420 path. Consuming the resulting Tuple by index
// at several coordinates per output pixel is the D2 defect and is miscompiled
// on Vulkan; use build_dng_render_stage4_rgb8_exprs directly and wrap each
// channel in its own single-value Func, exactly as the split family does.
//
// Templated rather than taking concrete parameter types so that each caller
// instantiates it on its OWN generator's input types, producing the identical
// Halide IR the un-extracted code produced. A non-template signature would
// have required wrapping the Inputs (e.g. into Funcs), and that wrapping would
// itself perturb the emitted code -- which the SHA gate would then report as a
// failure indistinguishable from a real extraction defect.
template <typename SampleFn, typename BufferInput1D, typename BufferInput2D,
          typename PackedInput1D, typename ScalarInput>
void build_dng_render_stage4_rgb(
    Halide::Var x, Halide::Var y,
    SampleFn sample,
    Halide::Expr src_extent_0,
    Halide::Expr src_extent_1,
    Halide::Expr src_scale,
    Halide::Expr orient_a_x, Halide::Expr orient_b_x, Halide::Expr orient_c_x,
    Halide::Expr orient_a_y, Halide::Expr orient_b_y, Halide::Expr orient_c_y,
    PackedInput1D& exp_ramp,
    PackedInput1D& tone_curve,
    PackedInput1D& encode_gamma,
    BufferInput1D& camera_white,
    BufferInput2D& camera_to_rgb,
    BufferInput2D& rgb_to_final,
    PackedInput1D& huesat_table,
    PackedInput1D& huesat_encode,
    PackedInput1D& huesat_decode,
    ScalarInput& huesat_hue_div,
    ScalarInput& huesat_sat_div,
    ScalarInput& huesat_val_div,
    ScalarInput& huesat_has_table,
    ScalarInput& huesat_has_encoding,
    PackedInput1D& look_table,
    PackedInput1D& look_encode,
    PackedInput1D& look_decode,
    ScalarInput& look_hue_div,
    ScalarInput& look_sat_div,
    ScalarInput& look_val_div,
    ScalarInput& look_has_table,
    ScalarInput& look_has_encoding,
    Halide::Func& rendered_rgb,
    const Halide::Type &source_pixel = Halide::UInt(16)) {
    Halide::Expr enc_r, enc_g, enc_b;
    build_dng_render_stage4_rgb8_exprs(
        x, y, sample, src_extent_0, src_extent_1, src_scale,
        orient_a_x, orient_b_x, orient_c_x,
        orient_a_y, orient_b_y, orient_c_y,
        exp_ramp, tone_curve, encode_gamma, camera_white,
        camera_to_rgb, rgb_to_final,
        huesat_table, huesat_encode, huesat_decode,
        huesat_hue_div, huesat_sat_div, huesat_val_div,
        huesat_has_table, huesat_has_encoding,
        look_table, look_encode, look_decode,
        look_hue_div, look_sat_div, look_val_div,
        look_has_table, look_has_encoding,
        enc_r, enc_g, enc_b, source_pixel);
    // THE RGBA8 BIRTH, and it stays exactly here. This reproduces the emission
    // the Expr builder used to perform internally -- cast<uint8_t> applied to
    // the same clamped-float expression -- so the IR every RGBA8 caller sees is
    // unchanged and the pinned archives (dng_render_stage4.a,
    // raw_bayer_fused_render.a) must not move. An 8-bit birth is CORRECT on
    // this path: the value's only consumer is a uint8 store, and it is never an
    // arithmetic operand. That is precisely the condition type rule (a) draws
    // the line on, which is why the yuv420 consumer births int32 instead.
    rendered_rgb(x, y) = Halide::Tuple(Halide::cast<uint8_t>(enc_r),
                                       Halide::cast<uint8_t>(enc_g),
                                       Halide::cast<uint8_t>(enc_b));
}

// The byte of channel `c` (0..3) of one interleaved RGBA8 output pixel, shared
// by every Stage4 RGBA8 kernel. The pixel order is a runtime input:
// `output_blue_first` == 0 stores red, green, blue, 255 (pool slots and the
// RGBA display surfaces); non-zero stores blue, green, red, 255 (the BGRA
// display surface on macOS, ceyx_display_surface.h). The colour values are
// the same in both orders; only the byte positions of red and blue swap.
inline Halide::Expr stage4_rgba8_channel(const Halide::Var &c, const Halide::Expr &red,
                                         const Halide::Expr &green, const Halide::Expr &blue,
                                         const Halide::Expr &output_blue_first) {
    const Halide::Expr blue_first = output_blue_first != 0;
    return Halide::select(c == 0, Halide::select(blue_first, blue, red),
                          c == 1, green,
                          c == 2, Halide::select(blue_first, red, blue),
                          Halide::cast<uint8_t>(255));
}

}  // namespace ceyx

#endif  // CEYX_DNG_RENDER_STAGE4_EXPR_H
