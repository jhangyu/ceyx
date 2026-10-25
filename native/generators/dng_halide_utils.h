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
#include "warp_fixed_point.h"
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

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
    std::vector<Halide::Func> per_pixel;  // channel-independent terms, see compute_warp_polynomial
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

// floor(a / 2^k) for a signed int32 `a`, the same on every backend. Halide
// v21's Vulkan codegen lowers `signed >> unsigned amount` (which is what
// `a >> 15` becomes) to a LOGICAL shift (CodeGen_Vulkan_Dev.cpp, shift_right),
// so a negative value would come out as a large positive one on Vulkan only.
// Here the sign bit is flipped (a + 2^31, as uint32), the unsigned value is
// shifted, and 2^(31 - k) is subtracted back. 1 <= k <= 31.
inline Halide::Expr warp_floor_shift(Halide::Expr a, Halide::Expr k) {
    Halide::Expr biased = Halide::cast<uint32_t>(a) ^ Halide::Internal::make_const(Halide::UInt(32), 0x80000000u);
    Halide::Expr shift = Halide::cast<uint32_t>(k);
    return Halide::cast<int32_t>(biased >> shift) -
           Halide::cast<int32_t>(Halide::Internal::make_const(Halide::UInt(32), 0x80000000u) >> shift);
}

// floor(a * b / 2^q) in 32-bit integer arithmetic, exact: a and b are split
// into 15-bit limbs so no partial product leaves int32 (Halide's Metal backend
// has no 64-bit integers). Requires |a|, |b| <= 2^29, 15 <= q <= 30 and a
// result below 2^29 in magnitude.
inline Halide::Expr warp_mul_shift(Halide::Expr a, Halide::Expr b, Halide::Expr q) {
    Halide::Expr a_high = warp_floor_shift(a, 15), a_low = a & 0x7FFF;
    Halide::Expr b_high = warp_floor_shift(b, 15), b_low = b & 0x7FFF;
    Halide::Expr middle = a_high * b_low + a_low * b_high;
    Halide::Expr low = (a_low * b_low) >> 15;
    // Left shifts of negative values are avoided: multiply by the power of two.
    return (a_high * b_high) * (1 << (30 - q)) + warp_floor_shift(middle + low, q - 15);
}

// Radial + tangential lens distortion polynomial -> bicubic base/phase, in the
// integer formats of warp_fixed_point.h. `rad_access(term, channel)` /
// `tan_access(term, channel)` return the radial (4, term 0 as k0 - 1) and
// tangential (2) coefficients of an output channel. One formula covers the
// radial-only, tangential-only and combined cases (a radial no-op has
// ratio - 1 == 0, a tangential no-op has zero terms):
//   src = dst + radius * (u * (ratio - 1) + tangential)
// per axis, with u = (dst - center) / radius; the y radius and inverse radius
// carry the pixel aspect scale. The channel-independent terms (u, v, rr and
// the tangential products) are Funcs of (x, y) returned in `per_pixel`, so a
// GPU schedule computes them once per pixel for all three channels
// (compute_at the output's innermost thread loop).
inline WarpCoords compute_warp_polynomial(
    Halide::Var x, Halide::Var y,
    Halide::Expr channel,
    Halide::Expr center_x, Halide::Expr center_y,
    Halide::Expr inv_radius_x, Halide::Expr inv_shift_x,
    Halide::Expr inv_radius_y, Halide::Expr inv_shift_y,
    Halide::Expr radius_x, Halide::Expr radius_y,
    std::function<Halide::Expr(int, Halide::Expr)> rad_access,
    std::function<Halide::Expr(int, Halide::Expr)> tan_access)
{
    using Halide::Expr;
    using Halide::Func;
    using namespace ceyx_warp;
    const int to_coefficient = kNormalizedBits - kCoefficientBits;
    auto mul = [&](Expr a, Expr b) { return warp_mul_shift(a, b, kCoefficientBits); };

    Func u("warp_u"), v("warp_v"), rr("warp_rr"), uu("warp_uu"), vv("warp_vv");
    u(x, y) = warp_mul_shift((x << kOffsetBits) - center_x, inv_radius_x, inv_shift_x);
    v(x, y) = warp_mul_shift((y << kOffsetBits) - center_y, inv_radius_y, inv_shift_y);
    rr(x, y) = Halide::min(warp_mul_shift(u(x, y), u(x, y), kNormalizedBits) +
                               warp_mul_shift(v(x, y), v(x, y), kNormalizedBits),
                           1 << kNormalizedBits);
    Expr uc = warp_floor_shift(u(x, y), to_coefficient), vc = warp_floor_shift(v(x, y), to_coefficient);
    uu(x, y) = mul(uc, uc);
    vv(x, y) = mul(vc, vc);

    auto rad = [&](int term) { return rad_access(term, channel); };
    auto tan = [&](int term) { return tan_access(term, channel); };
    auto by_rr = [&](Expr value) { return warp_mul_shift(rr(x, y), value, kNormalizedBits); };
    Expr ratio_minus_one = rad(0) + by_rr(rad(1) + by_rr(rad(2) + by_rr(rad(3))));

    Expr rrc = warp_floor_shift(rr(x, y), to_coefficient);
    Expr tan_h = mul(tan(1), rrc + 2 * uu(x, y)) + 2 * mul(mul(tan(0), uc), vc);
    Expr tan_v = mul(tan(0), rrc + 2 * vv(x, y)) + 2 * mul(mul(tan(1), uc), vc);

    // Q29 * Q27 >> 29 = Q27; Q14 radius * Q27 >> 26 = Q15 displacement.
    const int to_displacement = kRadiusBits + kCoefficientBits - kDisplacementBits;
    Expr disp_x = warp_mul_shift(radius_x,
                                 warp_mul_shift(u(x, y), ratio_minus_one, kNormalizedBits) + tan_h,
                                 to_displacement);
    Expr disp_y = warp_mul_shift(radius_y,
                                 warp_mul_shift(v(x, y), ratio_minus_one, kNormalizedBits) + tan_v,
                                 to_displacement);

    const int phase_shift = kDisplacementBits - kResampleSubsampleBits2D;
    WarpCoords coords;
    coords.frac_x_idx = warp_floor_shift(disp_x, phase_shift) & (kResampleSubsampleCount2D - 1);
    coords.frac_y_idx = warp_floor_shift(disp_y, phase_shift) & (kResampleSubsampleCount2D - 1);
    coords.base_x = x + warp_floor_shift(disp_x, kDisplacementBits) - 1;
    coords.base_y = y + warp_floor_shift(disp_y, kDisplacementBits) - 1;
    coords.per_pixel = {u, v, rr, uu, vv};
    return coords;
}

// The four bicubic tap weights (a = -0.75) of phase `phase` (0..31) at tap
// offsets -1, 0, 1, 2, scaled by 2^17 = 4 * 32^3. With t = n / 32 the kernel
// is (5n^3 - 288n^2 + 131072) / 2^17 for |t| < 1 and
// (-3n^3 + 480n^2 - 24576n + 393216) / 2^17 for 1 <= |t| < 2: exact integers
// whose sum is exactly 2^17 for every phase.
inline void warp_cubic_weights(Halide::Expr phase, Halide::Expr weights[4]) {
    auto inner = [](Halide::Expr n) { return ((5 * n - 288) * n) * n + 131072; };
    auto outer = [](Halide::Expr n) { return ((-3 * n + 480) * n - 24576) * n + 393216; };
    weights[0] = outer(kResampleSubsampleCount2D + phase);
    weights[1] = inner(phase);
    weights[2] = inner(kResampleSubsampleCount2D - phase);
    weights[3] = outer(2 * kResampleSubsampleCount2D - phase);
}

// Bicubic 4x4 interpolation with tile-bounds clamping, in 32-bit integer
// arithmetic. `sample_source(x, y, c)` returns the uint16 sample widened to
// int32 (the demosaic Func for the fused kernel, the src Func for the
// standalone warp). Returns the interpolated value rounded half up (int32);
// the caller clamps it to the output range.
inline Halide::Expr build_warp_bicubic_expr(
    Halide::Var x, Halide::Var y, Halide::Var c,
    const WarpCoords& coords,
    Halide::Expr tile_width, Halide::Expr tile_height,
    std::function<Halide::Expr(int, Halide::Expr, Halide::Expr)> tile_bounds_access,
    Halide::Expr tile_bounds_x_extent, Halide::Expr tile_bounds_y_extent,
    std::function<Halide::Expr(Halide::Expr, Halide::Expr, Halide::Expr)> sample_source)
{
    using Halide::Expr;
    using namespace ceyx_warp;
    Expr safe_tile_w = Halide::max(tile_width, 1);
    Expr safe_tile_h = Halide::max(tile_height, 1);
    Expr tile_x = Halide::clamp(x / safe_tile_w, 0, tile_bounds_x_extent - 1);
    Expr tile_y = Halide::clamp(y / safe_tile_h, 0, tile_bounds_y_extent - 1);

    Expr min_base_x = tile_bounds_access(0, tile_x, tile_y);
    Expr max_base_x = tile_bounds_access(1, tile_x, tile_y);
    Expr min_base_y = tile_bounds_access(2, tile_x, tile_y);
    Expr max_base_y = tile_bounds_access(3, tile_x, tile_y);

    Expr clipped_x = coords.base_x < min_base_x || coords.base_x > max_base_x;
    Expr clipped_y = coords.base_y < min_base_y || coords.base_y > max_base_y;

    Expr base_x_clamped = Halide::clamp(coords.base_x, min_base_x, max_base_x);
    Expr base_y_clamped = Halide::clamp(coords.base_y, min_base_y, max_base_y);

    Expr wx[4], wy[4];
    warp_cubic_weights(Halide::select(clipped_x, 0, coords.frac_x_idx), wx);
    warp_cubic_weights(Halide::select(clipped_y, 0, coords.frac_y_idx), wy);

    // A row is sum(w * s) with 17-bit weights and 16-bit samples, up to 2^34:
    // the sample is split into bytes, each byte sum fits int32, and the row is
    // carried as high * 256 + low. Shifted to Q12 (exact, 256 * high is a
    // multiple of 2^5) it fits int32 (< 2^29); the column weights go in as Q28.
    const int low_shift = kCubicWeightBits - kRowBits;
    Expr total = 0;
    for (int j = 0; j < 4; ++j) {
        Expr high = 0, low = 0;
        for (int i = 0; i < 4; ++i) {
            Expr sample = sample_source(base_x_clamped + i, base_y_clamped + j, c);
            high = high + wx[i] * (sample >> 8);
            low = low + wx[i] * (sample & 0xFF);
        }
        Expr row = high * (1 << (8 - low_shift)) + warp_floor_shift(low, low_shift);
        total = total + warp_mul_shift(row, wy[j] * (1 << (28 - kCubicWeightBits)), 28);
    }
    return warp_floor_shift(total + (1 << (kRowBits - 1)), kRowBits);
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
