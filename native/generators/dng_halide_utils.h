#pragma once

// ---------------------------------------------------------------------------
// W6-4 / TD-22: shared Halide IR helpers used by Stage3 demosaic / warp /
// fused-demosaic-warp AOT generators.
//
// Prior to W6 these helpers were duplicated verbatim (or nearly so) at the
// top of:
//   - native/generators/DngDemosaicGenerator.cpp
//   - native/generators/DngDemosaicWarpGenerator.cpp
//   - native/generators/RectilinearWarpGenerator.cpp
//
// `map_repeat_coord` had already drifted between copies:
//   * DngDemosaicGenerator.cpp           used `Expr(kCfaRepeat)` (= 2)
//   * DngDemosaicWarpGenerator.cpp       used a bare `Expr(2)` literal
//   * (RectilinearWarpGenerator.cpp did not need it)
// The unified helper here keeps the named `kCfaRepeat` constant so the
// intent (Bayer CFA 2x2 tile repeat at the buffer edge) is explicit.
//
// All helpers are `inline` and live in an anonymous namespace so each
// translation unit gets its own internal copy at -O2; no extra symbols
// leak into the `dng_decoder_native` dylib.
//
// Pure refactor — AOT outputs must be bit-exact vs pre-W6 (matrix PSNR
// numbers must not move; `nm -gU` must show no new/missing exports).
//
// M-3 dedup (W3): `build_demosaic_expr`, `compute_warp_polynomial`, and
// `build_warp_bicubic_expr` extract the 43-line demosaic and 100-line
// warp+bicubic blocks that were duplicated across the fused and fallback
// generators.  The warp helper parameterizes the sample source via a
// std::function so the fused generator passes its demosaic Func while
// the standalone warp passes its src Func.
// ---------------------------------------------------------------------------

#include "Halide.h"
#include <functional>
#include <map>
#include <set>
#include <string>

namespace {

// Halide's loop-invariant code motion lifts pure conditions such as
// `has_table != 0` out of a GPU kernel, and the kernel then receives each one
// as a scalar argument of type bool. The Vulkan backend packs scalar arguments
// into a uniform block, where a bool member is invalid SPIR-V (spirv-val
// rejects it) and drivers read it with an undefined width, so stale or
// neighbouring bytes change the value. This lowering pass runs after
// loop-invariant code motion and before the GPU loops are offloaded: every
// scalar bool variable that a GPU kernel reads from outside the kernel is
// widened to a 32-bit integer before the kernel and compared with zero inside
// it, so no kernel argument is a bool. The values are unchanged, so the output
// is identical on every backend.
class WidenBooleanKernelArguments : public Halide::Internal::IRMutator {
    using Halide::Internal::IRMutator::visit;

    class CollectFreeBooleanVariables : public Halide::Internal::IRVisitor {
        using Halide::Internal::IRVisitor::visit;

        std::set<std::string> bound_names;

        void visit(const Halide::Internal::Variable *variable) override {
            if (variable->type == Halide::Bool() && bound_names.count(variable->name) == 0) {
                free_variables.emplace(variable->name, variable);
            }
        }
        void visit(const Halide::Internal::Let *let) override {
            bound_names.insert(let->name);
            Halide::Internal::IRVisitor::visit(let);
        }
        void visit(const Halide::Internal::LetStmt *let) override {
            bound_names.insert(let->name);
            Halide::Internal::IRVisitor::visit(let);
        }
        void visit(const Halide::Internal::For *loop) override {
            bound_names.insert(loop->name);
            Halide::Internal::IRVisitor::visit(loop);
        }

    public:
        std::map<std::string, Halide::Expr> free_variables;
    };

    Halide::Internal::Stmt visit(const Halide::Internal::For *loop) override {
        if (!Halide::Internal::is_gpu(loop->for_type)) {
            return Halide::Internal::IRMutator::visit(loop);
        }
        // Outermost GPU loop: everything below it becomes one kernel.
        CollectFreeBooleanVariables collector;
        loop->accept(&collector);
        Halide::Internal::Stmt kernel = loop;
        for (const auto &[name, variable] : collector.free_variables) {
            const std::string widened_name = name + ".widened_to_int32";
            Halide::Expr widened = Halide::Internal::Variable::make(Halide::Int(32), widened_name);
            kernel = Halide::Internal::substitute(name, widened != 0, kernel);
            kernel = Halide::Internal::LetStmt::make(widened_name, Halide::cast<int32_t>(variable), kernel);
        }
        return kernel;
    }
};

// Registers WidenBooleanKernelArguments on a generator's pipeline. Call it
// from schedule() of every generator, on every target.
inline void widen_boolean_kernel_arguments(Halide::Pipeline pipeline) {
    pipeline.add_custom_lowering_pass(new WidenBooleanKernelArguments());
}

// Bayer CFA repeats every 2 pixels in each axis; used by the edge-repeat
// boundary logic in `map_repeat_coord` so that out-of-range sample
// coordinates wrap onto a same-color CFA site instead of the nearest pixel.
constexpr int kCfaRepeat = 2;

// Resample subsample table size used by bicubic phase indexing (32 phases).
constexpr int kResampleSubsampleBits2D = 5;
constexpr int kResampleSubsampleCount2D = 1 << kResampleSubsampleBits2D;

inline Halide::Expr positive_modulo(Halide::Expr v, Halide::Expr m) {
    return ((v % m) + m) % m;
}

// CFA-aware edge clamp.  When `coord` is outside [0, size), wrap by
// `kCfaRepeat` so the returned coordinate lands on the same CFA color
// as a naive boundary pixel would.  Matches the SDK's edge behaviour
// closely enough that fused demosaic + warp stays bit-exact vs the SDK
// reference at full image extent.
inline Halide::Expr map_repeat_coord(Halide::Expr coord, Halide::Expr size) {
    Halide::Expr repeat = Halide::min(Halide::Expr(kCfaRepeat), size);
    Halide::Expr start = size - repeat;
    return Halide::select(coord < 0,
                          positive_modulo(coord, repeat),
                          coord >= size,
                          start + positive_modulo(coord - start, repeat),
                          coord);
}

// Generalised CFA-aware edge clamp for repeats other than 2 (X-Trans is 6).
// Deliberately a SEPARATE function: `map_repeat_coord` above must keep
// emitting byte-identical IR, because the DNG demosaic/warp AOT outputs are
// pinned regression artifacts.  Re-expressing the old helper in
// terms of this one is therefore NOT acceptable, even though the bodies are
// structurally identical with repeat_n == kCfaRepeat.
inline Halide::Expr map_repeat_coord_n(Halide::Expr coord, Halide::Expr size,
                                       int repeat_n) {
    Halide::Expr repeat = Halide::min(Halide::Expr(repeat_n), size);
    Halide::Expr start = size - repeat;
    return Halide::select(coord < 0,
                          positive_modulo(coord, repeat),
                          coord >= size,
                          start + positive_modulo(coord - start, repeat),
                          coord);
}

inline Halide::Expr avg2_u16(Halide::Expr a, Halide::Expr b) {
    return Halide::cast<uint16_t>(
        (Halide::cast<uint32_t>(a) + Halide::cast<uint32_t>(b) +
         Halide::cast<uint32_t>(1)) >>
        1);
}

inline Halide::Expr avg4_u16(Halide::Expr a, Halide::Expr b, Halide::Expr c,
                             Halide::Expr d) {
    Halide::Expr total = Halide::cast<uint32_t>(a) + Halide::cast<uint32_t>(b) +
                         Halide::cast<uint32_t>(c) + Halide::cast<uint32_t>(d);
    return Halide::cast<uint16_t>((total + Halide::cast<uint32_t>(2)) >> 2);
}

// Cubic resampler weight (Mitchell-style 4-tap with a = -0.75).
inline Halide::Expr cubic_weight(Halide::Expr x) {
    const float a = -0.75f;
    x = Halide::abs(x);
    return Halide::select(
        x >= 2.0f, 0.0f,
        x >= 1.0f, (((a * x - 5.0f * a) * x + 8.0f * a) * x - 4.0f * a),
        (((a + 2.0f) * x - (a + 3.0f)) * x * x + 1.0f));
}

// ---------------------------------------------------------------------------
// M-3: Shared builder helpers for demosaic and warp IR dedup.
// ---------------------------------------------------------------------------

// Bilinear demosaic: 9-neighbor Bayer interpolation, phase-parameterized.
// `sample(sx, sy)` returns a uint16_t Halide::Expr for the CFA pixel at
// (sx, sy), with caller-defined boundary handling (typically
// map_repeat_coord).  Returns the select(c==0, R, c==1, G, B) expression.
//
// CFA phase (2026-08-16): `red_x` / `red_y` are the column / row parity of the
// red CFA site (0 or 1), i.e. red lives wherever `x % 2 == red_x` and
// `y % 2 == red_y`.  All four standard Bayer phases are covered by one
// expression:
//   RGGB -> (0, 0)   GRBG -> (1, 0)   GBRG -> (0, 1)   BGGR -> (1, 1)
// They are runtime Exprs (Input<int32_t> on the generators), not compile-time
// GeneratorParams: the AOT kernels are compiled once but the phase is a
// per-file property read from the DNG CFAPattern tag.  Passing (0, 0)
// reproduces the pre-2026-08-16 hard-coded RGGB behaviour bit-exactly.
inline Halide::Expr build_demosaic_expr(
    Halide::Var x, Halide::Var y, Halide::Var c,
    std::function<Halide::Expr(Halide::Expr, Halide::Expr)> sample,
    Halide::Expr red_x, Halide::Expr red_y)
{
    Halide::Expr center = sample(x, y);
    Halide::Expr n  = sample(x, y - 1);
    Halide::Expr s  = sample(x, y + 1);
    Halide::Expr w  = sample(x - 1, y);
    Halide::Expr e  = sample(x + 1, y);
    Halide::Expr nw = sample(x - 1, y - 1);
    Halide::Expr ne = sample(x + 1, y - 1);
    Halide::Expr sw = sample(x - 1, y + 1);
    Halide::Expr se = sample(x + 1, y + 1);

    Halide::Expr red_row = (y % 2) == red_y;
    Halide::Expr red_col = (x % 2) == red_x;
    Halide::Expr red_site        = red_row && red_col;
    Halide::Expr blue_site       = !red_row && !red_col;
    Halide::Expr green_on_red_row = red_row && !red_col;

    Halide::Expr r = Halide::select(red_site,
                        center,
                        blue_site,
                        avg4_u16(nw, ne, sw, se),
                        green_on_red_row,
                        avg2_u16(w, e),
                        avg2_u16(n, s));

    Halide::Expr g = Halide::select(red_site || blue_site,
                        avg4_u16(n, s, w, e),
                        center);

    Halide::Expr b = Halide::select(red_site,
                        avg4_u16(nw, ne, sw, se),
                        blue_site,
                        center,
                        green_on_red_row,
                        avg2_u16(n, s),
                        avg2_u16(w, e));

    return Halide::select(c == 0, r, c == 1, g, b);
}

// X-Trans 6x6 demosaic, MOVED here verbatim from RawXTransDemosaicGenerator.cpp
// (X-Trans fusion, 2026-10-02) so the two-stage kernel and the fused
// demosaic+render kernel run ONE body. The extraction is proven inert by the
// SHA-256 of raw_xtrans_demosaic.a before == after (same method as the
// dng_render_stage4_expr.h extraction).
//
// Returns the u16-ROUNDED value on purpose: the fused render's Stage-4 input is
// then bit-identical to the two-stage Stage-3 intermediate by construction.
// Normalize stays an unquantized float feeding the float mean -- do NOT switch
// to the Bayer kernel's quantized normalized Func; that changes bytes.
//
// width/height are the FULL-plane extents: the repeat-6 wrap and the 6x6 phase
// key are defined on the full plane, never on a crop. The repeat-6 edge rule
// lands out-of-range samples on a site of the same X-Trans phase, so the colour
// read stays consistent with the sample read.
// RawColorKey: Red=0, Green=1, Blue=2, which is also the channel order, so
// `key == c` is the own-channel test. Non-matching sites contribute a literal
// zero weight (not dropped) so the summation order matches the scalar
// reference term for term.
inline Halide::Expr build_xtrans_demosaic_expr(
    Halide::Expr x, Halide::Expr y, Halide::Expr c,
    std::function<Halide::Expr(Halide::Expr, Halide::Expr)> source_at,
    std::function<Halide::Expr(Halide::Expr, Halide::Expr)> cfa_at,
    std::function<Halide::Expr(Halide::Expr, Halide::Expr)> black_at,
    Halide::Expr width, Halide::Expr height,
    Halide::Expr black_width, Halide::Expr black_height,
    Halide::Expr inv_range)
{
    using Halide::Expr;
    auto norm = [&](Expr sx, Expr sy) {
        Expr mx = map_repeat_coord_n(sx, width, 6);
        Expr my = map_repeat_coord_n(sy, height, 6);
        Expr level = black_at(mx % black_width, my % black_height);
        Expr v = (Halide::cast<float>(source_at(mx, my)) - level) * inv_range;
        return Halide::clamp(v, 0.0f, 65535.0f);
    };
    auto key_at = [&](Expr sx, Expr sy) {
        Expr mx = map_repeat_coord_n(sx, width, 6);
        Expr my = map_repeat_coord_n(sy, height, 6);
        return cfa_at(mx % 6, my % 6);
    };

    Expr own = key_at(x, y);
    Expr center = norm(x, y);

    Expr weighted_sum = 0.0f;
    Expr weight_sum = 0.0f;
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            Expr k = key_at(x + dx, y + dy);
            Expr w = Halide::select(k == c, 1.0f / (1.0f + float(dx * dx + dy * dy)), 0.0f);
            weighted_sum += w * norm(x + dx, y + dy);
            weight_sum += w;
        }
    }
    Expr interpolated = weighted_sum / Halide::max(weight_sum, 1e-6f);

    Expr value = Halide::select(own == c, center, interpolated);
    return Halide::cast<uint16_t>(Halide::clamp(Halide::floor(value + 0.5f), 0.0f, 65535.0f));
}

// Intermediate warp coordinate result.
struct WarpCoords {
    Halide::Expr base_x, base_y;
    Halide::Expr frac_x_idx, frac_y_idx;
};

// The warp coefficients of each output channel, as scalar kernel arguments,
// channel-major: radial[channel * kWarpRadialTerms + term] and
// tangential[channel * kWarpTangentialTerms + term]. The host resolves which
// opcode plane serves each channel. Scalars, not buffers: a GPU thread then
// reads them from the argument block instead of issuing a memory load per
// coefficient and channel.
constexpr int kWarpChannels = 3;
constexpr int kWarpRadialTerms = 4;
constexpr int kWarpTangentialTerms = 2;

template <typename Coefficients>
Halide::Expr warp_channel_coefficient(const Coefficients& values, int terms, int term,
                                      Halide::Expr channel) {
    return Halide::select(channel == 0, values[term],
                          channel == 1, values[terms + term],
                          values[2 * terms + term]);
}

// Radial + tangential lens distortion polynomial → bicubic base/frac coords.
// `rad_access(coeff, channel)` and `tan_access(coeff, channel)` return the
// 4-coeff radial and 2-coeff tangential polynomial terms of an output channel.
inline WarpCoords compute_warp_polynomial(
    Halide::Var x, Halide::Var y,
    Halide::Expr channel,
    Halide::Expr center_x, Halide::Expr center_y,
    Halide::Expr norm_radius, Halide::Expr inv_norm_radius,
    Halide::Expr pixel_scale_v, Halide::Expr pixel_scale_v_inv,
    Halide::Expr is_rad_nop_all, Halide::Expr is_tan_nop_all,
    std::function<Halide::Expr(int, Halide::Expr)> rad_access,
    std::function<Halide::Expr(int, Halide::Expr)> tan_access)
{
    Halide::Expr diff_x = Halide::cast<float>(x) - center_x;
    Halide::Expr diff_y = Halide::cast<float>(y) - center_y;
    Halide::Expr diff_norm_x = diff_x * inv_norm_radius;
    Halide::Expr diff_norm_y = diff_y * inv_norm_radius;
    Halide::Expr diff_scaled_x = diff_norm_x;
    Halide::Expr diff_scaled_y = diff_norm_y * pixel_scale_v;
    Halide::Expr rr = Halide::min(diff_scaled_x * diff_scaled_x +
                                  diff_scaled_y * diff_scaled_y, 1.0f);

    Halide::Expr ratio = rad_access(0, channel) +
        rr * (rad_access(1, channel) +
              rr * (rad_access(2, channel) +
                    rr * rad_access(3, channel)));

    Halide::Expr tan_v = tan_access(0, channel) *
                            (rr + 2.0f * diff_scaled_y * diff_scaled_y) +
                         (2.0f * tan_access(1, channel) *
                            diff_scaled_x * diff_scaled_y);
    Halide::Expr tan_h = tan_access(1, channel) *
                            (rr + 2.0f * diff_scaled_x * diff_scaled_x) +
                         (2.0f * tan_access(0, channel) *
                            diff_scaled_x * diff_scaled_y);

    Halide::Expr src_x_rad  = center_x + diff_x * ratio;
    Halide::Expr src_y_rad  = center_y + diff_y * ratio;
    Halide::Expr src_x_tan  = Halide::cast<float>(x) + norm_radius * tan_h;
    Halide::Expr src_y_tan  = Halide::cast<float>(y) +
                              norm_radius * tan_v * pixel_scale_v_inv;
    Halide::Expr src_x_both = center_x +
        norm_radius * (diff_norm_x * ratio + tan_h);
    Halide::Expr src_y_both = center_y +
        norm_radius * (diff_norm_y * ratio + tan_v * pixel_scale_v_inv);

    Halide::Expr src_x = Halide::select(is_tan_nop_all != 0,
                            src_x_rad,
                            is_rad_nop_all != 0,
                            src_x_tan,
                            src_x_both);
    Halide::Expr src_y = Halide::select(is_tan_nop_all != 0,
                            src_y_rad,
                            is_rad_nop_all != 0,
                            src_y_tan,
                            src_y_both);

    Halide::Expr src_x_floor = Halide::floor(src_x);
    Halide::Expr src_y_floor = Halide::floor(src_y);

    Halide::Expr frac_x_idx = Halide::clamp(
        Halide::cast<int>(Halide::floor(
            (src_x - src_x_floor) * kResampleSubsampleCount2D)),
        0, kResampleSubsampleCount2D - 1);
    Halide::Expr frac_y_idx = Halide::clamp(
        Halide::cast<int>(Halide::floor(
            (src_y - src_y_floor) * kResampleSubsampleCount2D)),
        0, kResampleSubsampleCount2D - 1);

    Halide::Expr base_x = Halide::cast<int>(src_x_floor) - 1;
    Halide::Expr base_y = Halide::cast<int>(src_y_floor) - 1;

    return {base_x, base_y, frac_x_idx, frac_y_idx};
}

// Bicubic 4×4 interpolation with tile-bounds clamping.
// Returns the interpolated float value; caller casts to output type and
// assigns to dst.  `sample_source(x, y, c)` returns a float Expr from
// the source domain (clamped demosaic Func for fused, clamped src Func
// for standalone warp).
inline Halide::Expr build_warp_bicubic_expr(
    Halide::Var x, Halide::Var y, Halide::Var c,
    const WarpCoords& coords,
    Halide::Expr tile_width, Halide::Expr tile_height,
    std::function<Halide::Expr(int, Halide::Expr, Halide::Expr)> tile_bounds_access,
    Halide::Expr tile_bounds_x_extent, Halide::Expr tile_bounds_y_extent,
    std::function<Halide::Expr(Halide::Expr, Halide::Expr, Halide::Expr)> sample_source)
{
    Halide::Expr safe_tile_w = Halide::max(tile_width, 1);
    Halide::Expr safe_tile_h = Halide::max(tile_height, 1);
    Halide::Expr tile_x = Halide::clamp(x / safe_tile_w, 0,
                                        tile_bounds_x_extent - 1);
    Halide::Expr tile_y = Halide::clamp(y / safe_tile_h, 0,
                                        tile_bounds_y_extent - 1);

    Halide::Expr min_base_x = tile_bounds_access(0, tile_x, tile_y);
    Halide::Expr max_base_x = tile_bounds_access(1, tile_x, tile_y);
    Halide::Expr min_base_y = tile_bounds_access(2, tile_x, tile_y);
    Halide::Expr max_base_y = tile_bounds_access(3, tile_x, tile_y);

    Halide::Expr clipped_x = coords.base_x < min_base_x ||
                             coords.base_x > max_base_x;
    Halide::Expr clipped_y = coords.base_y < min_base_y ||
                             coords.base_y > max_base_y;

    Halide::Expr base_x_clamped = Halide::clamp(coords.base_x,
                                                min_base_x, max_base_x);
    Halide::Expr base_y_clamped = Halide::clamp(coords.base_y,
                                                min_base_y, max_base_y);

    Halide::Expr frac_x = Halide::select(clipped_x,
                    0.0f,
                    Halide::cast<float>(coords.frac_x_idx) /
                        kResampleSubsampleCount2D);
    Halide::Expr frac_y = Halide::select(clipped_y,
                    0.0f,
                    Halide::cast<float>(coords.frac_y_idx) /
                        kResampleSubsampleCount2D);

    Halide::Expr w0x = cubic_weight((-1.0f) - frac_x);
    Halide::Expr w1x = cubic_weight(0.0f - frac_x);
    Halide::Expr w2x = cubic_weight(1.0f - frac_x);
    Halide::Expr w3x = cubic_weight(2.0f - frac_x);
    Halide::Expr sumx = w0x + w1x + w2x + w3x;
    w0x /= sumx;  w1x /= sumx;  w2x /= sumx;  w3x /= sumx;

    Halide::Expr w0y = cubic_weight((-1.0f) - frac_y);
    Halide::Expr w1y = cubic_weight(0.0f - frac_y);
    Halide::Expr w2y = cubic_weight(1.0f - frac_y);
    Halide::Expr w3y = cubic_weight(2.0f - frac_y);
    Halide::Expr sumy = w0y + w1y + w2y + w3y;
    w0y /= sumy;  w1y /= sumy;  w2y /= sumy;  w3y /= sumy;

    auto sample_row = [&](Halide::Expr yy,
                          Halide::Expr wx0, Halide::Expr wx1,
                          Halide::Expr wx2, Halide::Expr wx3) {
        return wx0 * sample_source(base_x_clamped + 0, yy, c) +
               wx1 * sample_source(base_x_clamped + 1, yy, c) +
               wx2 * sample_source(base_x_clamped + 2, yy, c) +
               wx3 * sample_source(base_x_clamped + 3, yy, c);
    };

    Halide::Expr row0 = sample_row(base_y_clamped + 0, w0x, w1x, w2x, w3x);
    Halide::Expr row1 = sample_row(base_y_clamped + 1, w0x, w1x, w2x, w3x);
    Halide::Expr row2 = sample_row(base_y_clamped + 2, w0x, w1x, w2x, w3x);
    Halide::Expr row3 = sample_row(base_y_clamped + 3, w0x, w1x, w2x, w3x);

    return w0y * row0 + w1y * row1 + w2y * row2 + w3y * row3;
}

// The ONE box-filter downscale of the Stage-4 source, shared by every scaled
// Stage-4 kernel on both families (non-split pre-average RGBA8 and yuv420,
// split RGBA8 and yuv420), so the families cannot disagree on geometry.
//
// Defines box_average(x, y, c): the camera-space mean, in float, of the source
// cell covered by the UNORIENTED output pixel (output_column, output_row),
// BEFORE any colour math (pre-average). output_column/output_row are either
// x/y themselves (the caller indexes box_average by the unoriented output
// coordinate) or Exprs over x/y (the caller indexes it by the oriented
// destination coordinate). Either way they must already be clamped into
// [0, output_extent).
//
// Cell convention: output pixel x covers source columns
// [x*source_width/output_width, (x+1)*source_width/output_width), an exact
// integer-ratio box, so cells tile the source exactly and neighbours differ by
// at most one pixel. The reduction domain is sized to the worst-case cell (its
// bounds depend only on the inputs, never on x/y, as Halide requires), surplus
// taps are masked out, and the divisor is the true cell area. When the output
// is not smaller than the source the cell is one tap (passthrough).
//
// source_sample(column, row, channel) returns the source sample at a
// coordinate in [0, source_width) x [0, source_height); any crop offset or
// buffer layout is the caller's business.
//
// box_average itself is pure and must stay INLINE (never compute_at'd): a Func
// materialised at a GPU block level becomes a Workgroup array (see
// DngRenderGenerator.cpp, DngRenderStage4Android class comment).
//
// Returns the cell-sum accumulator, the only Func the box materialises. Its
// element type is float (32 bits). Callers that leave it unscheduled get Halide's
// default placement (innermost consumer loop), which is what an inline sum()
// gets; the archives built that way are unchanged by this function existing.
// A caller may schedule it per GPU thread instead (see the split scaled
// kernels): with box_average indexed by the destination coordinate, each
// thread needs a fixed-size region, so it is private per-thread storage, not a
// frame-sized device heap.
template <typename SourceSampleFn>
inline Halide::Func define_box_downscale_average(Halide::Func &box_average,
                                         Halide::Var x, Halide::Var y,
                                         Halide::Var c,
                                         Halide::Expr output_column,
                                         Halide::Expr output_row,
                                         SourceSampleFn source_sample,
                                         Halide::Expr source_width,
                                         Halide::Expr source_height,
                                         Halide::Expr output_width,
                                         Halide::Expr output_height) {
    using namespace Halide;
    Expr safe_output_width = max(output_width, 1);
    Expr safe_output_height = max(output_height, 1);

    Expr cell_begin_x = (output_column * source_width) / safe_output_width;
    Expr cell_end_x = ((output_column + 1) * source_width) / safe_output_width;
    Expr cell_begin_y = (output_row * source_height) / safe_output_height;
    Expr cell_end_y = ((output_row + 1) * source_height) / safe_output_height;
    Expr cell_width = max(cell_end_x - cell_begin_x, 1);
    Expr cell_height = max(cell_end_y - cell_begin_y, 1);

    Expr maximum_cell_width =
        (source_width + safe_output_width - 1) / safe_output_width + 1;
    Expr maximum_cell_height =
        (source_height + safe_output_height - 1) / safe_output_height + 1;
    // The Halide-side name stays "r" so the pre-average archives emit the same
    // IR they emitted before this helper existed.
    RDom cell_domain(0, maximum_cell_width, 0, maximum_cell_height, "r");
    Expr in_cell = (cell_domain.x < cell_width) && (cell_domain.y < cell_height);
    Expr sample_column = clamp(cell_begin_x + cell_domain.x, 0, source_width - 1);
    Expr sample_row = clamp(cell_begin_y + cell_domain.y, 0, source_height - 1);

    // sum(Expr, Func) is the inline reduction with a caller-visible Func; the
    // name "sum" is the one the anonymous form uses, so unscheduled callers
    // emit the same IR. Its pure arguments are the free Vars of the summand.
    Func cell_sum("sum");
    box_average(x, y, c) =
        sum(select(in_cell,
                   cast<float>(source_sample(sample_column, sample_row, c)),
                   0.0f),
            cell_sum) /
        cast<float>(cell_width * cell_height);
    return cell_sum;
}

// The ONE schedule of an interleaved RGBA8 output dst(x, y, c), c in [0, 4),
// shared by every kernel that writes one (the split Stage-4 kernels and the
// fused Bayer / X-Trans / linear-RGB render kernels), so they cannot drift.
// Fully inlined -- NO compute_at producer (see the DngRenderStage4Android
// class comment in DngRenderGenerator.cpp).
//
// GPU: one 4-byte vector store per pixel. The three channel expressions sit
// in ONE stored value, so the colour body (and, in a fused kernel, the
// demosaic) is evaluated once per pixel. unroll(c) emitted one store per
// channel, each carrying its own copy of the whole body: Halide CSE works per
// stored expression, and a GPU shader compiler need not merge the copies
// (measured on Mali-G925: the fused X-Trans kernel took ~2x the two-stage
// route with unroll(c); Metal hid it).
template <typename OutputT>
inline void schedule_rgba8_output(const Halide::Target &target,
                                  bool guard_tail, OutputT &dst) {
    Halide::Var x("x"), y("y"), c("c");
    if (target.has_gpu_feature()) {
        Halide::Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
        dst.bound(c, 0, 4)
           .reorder(c, x, y);
        if (guard_tail) {
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16,
                         Halide::TailStrategy::GuardWithIf);
        } else {
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16);
        }
        dst.vectorize(c);
    } else {
        Halide::Var yo("yo"), yi("yi");
        dst.bound(c, 0, 4)
           .reorder(c, x, y)
           .split(y, yo, yi, 32)
           .parallel(yo)
           .vectorize(x, 8)
           .unroll(c);
    }
}

}  // namespace
