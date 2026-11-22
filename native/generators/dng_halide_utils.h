#pragma once

// ---------------------------------------------------------------------------
// W6-4 / TD-22: shared Halide IR helpers used by Stage3 demosaic / warp /
// fused-demosaic-warp AOT generators.
//
// Prior to W6 these helpers were duplicated verbatim (or nearly so) at the
// top of:
//   - the standalone Bayer demosaic generator (since replaced by the
//     table-driven DngCfaDemosaicGenerator.cpp)
//   - native/generators/DngDemosaicWarpGenerator.cpp
//   - native/generators/RectilinearWarpGenerator.cpp
//
// `map_repeat_coord` had already drifted between copies:
//   * the standalone Bayer generator    used `Expr(kCfaRepeat)` (= 2)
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
// `build_demosaic_expr` and `build_exact_warp_expr` hold the demosaic and the
// exact SDK warp shared by the fused and standalone generators. The warp
// helper parameterizes the sample source via a std::function so the fused
// generator passes its demosaic Func while the standalone warp passes its
// src Func.
// ---------------------------------------------------------------------------

#include "Halide.h"
#include "../include/dng_warp_halide.h"
#include "df32_fast_position.h"
#include "sdk_f32_exact.h"
#include "sdk_f64_exact.h"
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

// The Vulkan backend packs the scalar arguments of a GPU kernel into a uniform
// block, and drivers misread members narrower than 32 bits. A bool member
// (loop-invariant code motion lifts pure conditions such as `has_table != 0`
// out of a kernel) is invalid SPIR-V that the Mali driver reads with the wrong
// width, so neighbouring bytes change the value; a 16-bit member (a uint16
// Input) is read by the Adreno driver as a different, run-to-run varying
// value. This lowering pass runs after loop-invariant code motion and before
// the GPU loops are offloaded: every scalar variable narrower than 32 bits that
// a GPU kernel reads from outside the kernel is widened to 32 bits before the
// kernel (bool to int32, integers keep their signedness, floats become
// float32) and cast back inside it (a bool compares with zero), so no kernel
// argument is narrower than 32 bits. Every widening is exact, so the output
// is identical on every backend.
class WidenNarrowScalarKernelArguments : public Halide::Internal::IRMutator {
    using Halide::Internal::IRMutator::visit;

    static constexpr int kKernelArgumentBits = 32;

    class CollectFreeNarrowScalarVariables : public Halide::Internal::IRVisitor {
        using Halide::Internal::IRVisitor::visit;

        std::set<std::string> bound_names;

        void visit(const Halide::Internal::Variable *variable) override {
            if (variable->type.bits() < kKernelArgumentBits && bound_names.count(variable->name) == 0) {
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
        CollectFreeNarrowScalarVariables collector;
        loop->accept(&collector);
        Halide::Internal::Stmt kernel = loop;
        for (const auto &[name, variable] : collector.free_variables) {
            const Halide::Type narrow_type = variable.type();
            const Halide::Type widened_type = narrow_type.is_bool()    ? Halide::Int(kKernelArgumentBits)
                                              : narrow_type.is_float() ? Halide::Float(kKernelArgumentBits)
                                                                       : narrow_type.with_bits(kKernelArgumentBits);
            const std::string widened_name = name + ".widened_to_32_bits";
            Halide::Expr widened = Halide::Internal::Variable::make(widened_type, widened_name);
            Halide::Expr restored = narrow_type.is_bool() ? widened != 0 : Halide::cast(narrow_type, widened);
            kernel = Halide::Internal::substitute(name, restored, kernel);
            kernel = Halide::Internal::LetStmt::make(widened_name, Halide::cast(widened_type, variable), kernel);
        }
        return kernel;
    }
};

// Registers WidenNarrowScalarKernelArguments on a generator's pipeline. Call it
// from schedule() of every generator, on every target.
inline void widen_narrow_scalar_kernel_arguments(Halide::Pipeline pipeline) {
    pipeline.add_custom_lowering_pass(new WidenNarrowScalarKernelArguments());
}

// Bayer CFA repeats every 2 pixels in each axis; used by the edge-repeat
// boundary logic in `map_repeat_coord` so that out-of-range sample
// coordinates wrap onto a same-color CFA site instead of the nearest pixel.
constexpr int kCfaRepeat = 2;

// CFA-aware edge clamp.  When `coord` is outside [0, size), wrap by the CFA
// repeat (`repeat_n`: 2 for Bayer, 6 for X-Trans) so the returned coordinate
// lands on the same CFA color as a naive boundary pixel would:
//   coord < 0      -> coord mod repeat
//   coord >= size  -> start + (coord - start) mod repeat, start = size - repeat
// Matches the SDK's edge behaviour closely enough that fused demosaic + warp
// stays bit-exact vs the SDK reference at full image extent.
// ONE modulo per coordinate: Halide's `%` is Euclidean (never negative for a
// positive divisor), so the two edge cases share one `(coord - base) % repeat`
// with base 0 below the image and start above it. A runtime-divisor modulo is
// a full integer division in the kernel; the earlier form (two edge branches,
// each ((v % m) + m) % m) emitted four per coordinate, 50 of the X-Trans
// demosaic's 2.7k SPIR-V instructions, and they dominated its first-use
// pipeline compile on Adreno.
// Bayer (repeat_n 2): repeat = min(2, size) is 2, or 1 for size 1 (size >= 1),
// so the Euclidean modulo is the low bit, or 0, and the kernel has no division
// at all (-12 ms per rgba8 fused dispatch on Adreno, warm-gpu-opus probe C).
// The shorter `& (repeat - 1)` trips a Halide simplifier internal error
// (variable replaced with a (void *) expression) in dng_demosaic_bilinear.
// X-Trans keeps the modulo: min(6, size) is not a power of two.
inline Halide::Expr map_repeat_coord_n(Halide::Expr coord, Halide::Expr size,
                                       int repeat_n) {
    Halide::Expr repeat = Halide::min(Halide::Expr(repeat_n), size);
    Halide::Expr start = size - repeat;
    Halide::Expr base = Halide::select(coord < 0, 0, start);
    Halide::Expr wrapped = repeat_n == kCfaRepeat ? Halide::select(size >= 2, (coord - base) & 1, 0)
                                                  : (coord - base) % repeat;
    return Halide::select(coord < 0 || coord >= size,
                          base + wrapped,
                          coord);
}

inline Halide::Expr map_repeat_coord(Halide::Expr coord, Halide::Expr size) {
    return map_repeat_coord_n(coord, size, kCfaRepeat);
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
//
// The Stage 3 generators' `pixel` GeneratorParam: uint16, or float32 for a
// float Stage 2; the 2-D mosaic and the 3-D interleaved RGB output carry it.
template <typename Mosaic, typename Rgb>
void configure_stage3_pixel(const Halide::Type& pixel, Mosaic& mosaic, Rgb& rgb, const char* generator) {
    if (pixel != Halide::UInt(16) && pixel != Halide::Float(32)) {
        std::ostringstream message;
        message << generator << " pixel must be uint16 or float32, got " << pixel;
        throw Halide::CompileError(message.str());
    }
    mosaic.set_type(pixel);
    mosaic.set_dimensions(2);
    rgb.set_type(pixel);
    rgb.set_dimensions(3);
}

// A float32 `sample` (a float Stage 2) takes the DNG SDK's float form instead
// (build_demosaic_expr_float32); the uint16 expression below is unchanged.
inline Halide::Expr build_demosaic_expr_float32(
    const Halide::Expr& center, const Halide::Expr& n, const Halide::Expr& s,
    const Halide::Expr& w, const Halide::Expr& e, const Halide::Expr& nw,
    const Halide::Expr& ne, const Halide::Expr& sw, const Halide::Expr& se,
    const Halide::Expr& red_site, const Halide::Expr& blue_site,
    const Halide::Expr& green_on_red_row, const Halide::Var& c) {
    using Halide::Expr;
    // SDK RefBilinearRow32 (dng_reference.cpp): total = 0.0f, then
    // total += pixel * weight over the kernel taps in row-column scan order
    // (dng_bilinear_kernel::Finalize, dng_mosaic_info.cpp); no clamp, no
    // scale. The 2x2 Bayer kernels (dng_mosaic_info.cpp, the kernel.Add
    // calls): the same colour is the centre with weight 1; the green at a red
    // or blue site is n, w, e, s at 0.25; the red at a blue site (and the
    // blue at a red site) is nw, ne, sw, se at 0.25; the pairs (w, e) and
    // (n, s) are 0.5. The SDK float weights are weight16 / 256, the same
    // values. Multiply and add are the integer-emulated real32 operations
    // (sdk_f32_exact.h; subnormals kept on every backend), with the SDK
    // reference CPU's NaN operand choice (f32_propagate_nan): the total is
    // the Stage 3 image itself, so NaN payloads are part of the result.
    // An unused slot adds +0 * 1 = +0, which leaves the total's bits
    // unchanged: the total starts at +0 and is never -0 (only -0 + -0 gives
    // -0), and a NaN total is kept by f32_propagate_nan.
    constexpr int kSlots = 4;
    constexpr uint32_t kWeightOne = 0x3F800000u;      // 1.0f
    constexpr uint32_t kWeightHalf = 0x3F000000u;     // 0.5f
    constexpr uint32_t kWeightQuarter = 0x3E800000u;  // 0.25f
    auto bits = [](const Expr& value) { return Halide::reinterpret(Halide::UInt(32), value); };
    struct Kernel {
        std::vector<Expr> taps;  // float bits, scan order
        uint32_t weight;
        Expr tap(int slot) const { return slot < static_cast<int>(taps.size()) ? taps[slot] : ceyx_f32::u32(0); }
        Expr weight_bits(int slot) const {
            return ceyx_f32::u32(slot < static_cast<int>(taps.size()) ? weight : kWeightOne);
        }
    };
    const Kernel centre{{bits(center)}, kWeightOne};
    const Kernel cross{{bits(n), bits(w), bits(e), bits(s)}, kWeightQuarter};
    const Kernel diagonal{{bits(nw), bits(ne), bits(sw), bits(se)}, kWeightQuarter};
    const Kernel row_pair{{bits(w), bits(e)}, kWeightHalf};
    const Kernel column_pair{{bits(n), bits(s)}, kWeightHalf};
    // cases: (condition, kernel) in select order, then the kernel otherwise.
    auto channel = [&](const std::vector<std::pair<Expr, const Kernel*>>& cases, const Kernel& otherwise) {
        ceyx_f64::Builder b;
        Expr total = ceyx_f32::u32(0);
        for (int slot = 0; slot < kSlots; ++slot) {
            Expr tap = otherwise.tap(slot), weight = otherwise.weight_bits(slot);
            for (auto it = cases.rbegin(); it != cases.rend(); ++it) {
                tap = Halide::select(it->first, it->second->tap(slot), tap);
                weight = Halide::select(it->first, it->second->weight_bits(slot), weight);
            }
            tap = b.ops.bind(tap);
            weight = b.ops.bind(weight);
            Expr product = b.ops.bind(ceyx_f32::f32_propagate_nan(tap, weight, ceyx_f32::f32_mul(tap, weight)));
            total = b.ops.bind(ceyx_f32::f32_propagate_nan(total, product, ceyx_f32::f32_add(total, product)));
        }
        return Halide::reinterpret(Halide::Float(32), b.wrap(total));
    };
    Expr r = channel({{red_site, &centre}, {blue_site, &diagonal}, {green_on_red_row, &row_pair}}, column_pair);
    Expr g = channel({{red_site || blue_site, &cross}}, centre);
    Expr b = channel({{red_site, &diagonal}, {blue_site, &centre}, {green_on_red_row, &column_pair}}, row_pair);
    return Halide::select(c == 0, r, c == 1, g, b);
}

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

    if (center.type() == Halide::Float(32)) {
        return build_demosaic_expr_float32(center, n, s, w, e, nw, ne, sw, se, red_site, blue_site,
                                           green_on_red_row, c);
    }
    if (center.type() != Halide::UInt(16)) {
        std::ostringstream message;
        message << "build_demosaic_expr: sample must be uint16 or float32, got " << center.type();
        throw Halide::CompileError(message.str());
    }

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
// coordinate % 6 for coordinate >= 0, in 32-bit unsigned arithmetic only.
// Halide lowers a constant-divisor `% 6` on Vulkan through a 64-bit multiply
// (OpTypeInt 64) and on Metal through a plain `%`; the DNG SDK divides in 32
// bits. 65536 == 1 (mod 3), so two 16-bit folds keep the value mod 3 below
// 2^16, where (f * 43691) >> 17 == f / 3 exactly (43691 * 3 == 2^17 + 1) and the
// product stays below 2^32. The residue mod 2 is the low bit; the pair
// (mod 2, mod 3) is recombined by CRT: 3 * mod2 + 4 * mod3, minus 6 when >= 6.
inline Halide::Expr modulo_six_nonnegative(Halide::Expr coordinate) {
    using Halide::Expr;
    auto unsigned_constant = [](uint32_t constant) { return Expr(constant); };
    Expr value = Halide::cast<uint32_t>(coordinate);
    Expr folded = (value & unsigned_constant(0xFFFF)) + (value >> unsigned_constant(16));
    folded = (folded & unsigned_constant(0xFFFF)) + (folded >> unsigned_constant(16));
    Expr third = (folded * unsigned_constant(43691)) >> unsigned_constant(17);
    Expr mod_three = folded - unsigned_constant(3) * third;
    Expr combined = unsigned_constant(3) * (value & unsigned_constant(1)) + unsigned_constant(4) * mod_three;
    Expr residue = Halide::cast<int32_t>(Halide::select(combined >= unsigned_constant(6),
                                                        combined - unsigned_constant(6), combined));
    // The residue is in [0, 5] by the arithmetic above; the promise lets bounds
    // inference size the CFA lookup the way `% 6` did, and emits no code.
    return Halide::unsafe_promise_clamped(residue, 0, 5);
}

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
        return cfa_at(modulo_six_nonnegative(mx), modulo_six_nonnegative(my));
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

// ---------------------------------------------------------------------------
// The DNG SDK's WarpRectilinear, bit for bit: the ONE warp expression of the
// standalone kernel (rectilinear_warp, opcode chain) and the fused Bayer
// kernel (dng_demosaic_warp). It repeats SDK dng_filter_warp
// (dng_lens_correction.cpp) per output pixel and channel:
//   GetSrcPixelPosition        real64, operation by operation (sdk_f64_exact.h);
//                              per-row / per-column terms come precomputed
//                              from the host (same SDK operations)
//   ProcessArea                sInt = (int32) floor(sPos), sFct =
//                              (int32) ((sPos - sInt) * 32), resample offset,
//                              clip to the SDK tile's [hMin, hMax] x [vMin, vMax]
//                              (fraction 0 when clipped), then
//                              total += w[j] * s[j] over the 4 x 4 taps in
//                              row-major order in real32 (sdk_f32_exact.h),
//                              Pin_real32, and the SDK float -> uint16 store.
// Argument layout: ceyx_exact_warp in include/dng_warp_halide.h. `mode` selects
// the SDK branch (radial only / tangential only / both); the caller
// specializes the output on it so a kernel evaluates one branch.
// ---------------------------------------------------------------------------
struct ExactWarpBindings {
    std::function<Halide::Expr(Halide::Expr word)> param;                    // uint32
    std::function<Halide::Expr(int word, Halide::Expr y)> row;               // uint32, buffer row y
    std::function<Halide::Expr(int word, Halide::Expr x)> col;               // uint32, buffer column x
    std::function<Halide::Expr(int kind, Halide::Expr tx, Halide::Expr ty)> tile_bounds;
    Halide::Expr mode;
    Halide::Expr origin_x, origin_y;  // SDK bounds.l / bounds.t of the image
    // The sample at buffer coordinates: the uint16 value for a uint16 `pixel`,
    // the uint32 float bits for a float32 `pixel`; the caller clamps to the
    // image (the SDK reads its source buffer with edge_repeat).
    std::function<Halide::Expr(Halide::Expr x, Halide::Expr y, Halide::Expr c)> sample;
    // The image's element type: UInt(16), or Float(32) for a float image (the
    // SDK copies its samples into the float buffer and the pinned result back
    // unchanged: no load scale, no rounding store; the warp's value is then
    // Float(32) instead of uint16).
    Halide::Type pixel = Halide::UInt(16);
    // The image's pixel range (65535, or 255 for a widened 8-bit image) of a
    // uint16 `pixel`: the SDK's load scale 1.0f / range and store scale (real32) range.
    uint32_t pixel_range = kSdkPixelRange16;
};

// GetSrcPixelPosition's rr = Min_real64 (diffNormSqr.v + diffNormSqr.h, 1.0)
// of output pixel (x, y) does not depend on the plane. The SDK computes it
// again for every plane, with the same operations on the same values, so one
// evaluation per pixel gives the same bits. radius_squared holds it as (hi, lo)
// words; the GPU schedules compute it once per thread, before the channel loop.
//
// `tap` is ProcessArea's first tap of (x, y, c): Tuple(a, b) of int32.
// Its pure definition is the fast path (fast_tap: the identity-plane bins,
// then the double-f32 chain in an update only on the other planes):
// a = both axes' subsample bins (sInt << 5 | sFct) relative to 32 * the
// destination coordinate, 16 bits each (kFastTapOffsetLimit), or
// kFastTapUndecided; b = kFastTapMarker. One value for both axes: Halide
// lowers each Tuple element as its own expression, so the position chain the
// axes share would otherwise run once per axis. Its update runs the real64
// path only where a == kFastTapUndecided (the loops of
// define_exact_warp_position_loops): an RDom `where`, so a real branch in
// the kernel, not a select. It writes
// (a, b) = the packed h and v taps (kPackedWholeLimit in dng_warp_halide.h;
// never kFastTapMarker). Schedule both definitions per GPU thread.
struct ExactWarpSharedTerms {
    Halide::Func radius_squared{"exact_warp_radius_squared"};  // rr
    Halide::Func clip_window{"exact_warp_clip_window"};        // h_min, h_max, v_min, v_max
    Halide::Func tap{"exact_warp_tap"};                        // first tap, see above
    Halide::Func fast_tap{"exact_warp_fast_tap"};              // tap's pure value: the fast path
    // The real64 path in loops (define_exact_warp_position_loops).
    Halide::Func radial_ratio{"exact_warp_radial_ratio"};  // (hi, lo)
    Halide::Func position{"exact_warp_position"};          // packed tap of axis 0 (h) or 1 (v)
};

constexpr int32_t kFastTapOffsetLimit = (1 << 15) - 1;
// Not INT32_MIN: Halide's Metal back end prints it as a long literal, which
// makes MSL's select() ambiguous.
constexpr int32_t kFastTapUndecided = INT32_MIN + 1;  // h offset -2^15: outside the limit
constexpr int32_t kFastTapMarker = INT32_MIN + 1;     // below every packed tap (>= -2^30)

// ProcessArea's (sInt, sFct) of one axis as one int32 (dng_warp_halide.h).
inline Halide::Expr pack_exact_warp_tap(Halide::Expr whole, Halide::Expr fraction) {
    namespace ew = ceyx_exact_warp;
    return Halide::clamp(whole, -ew::kPackedWholeLimit, ew::kPackedWholeLimit - 1) * ew::kPackedFractionRange +
           (fraction & (ew::kPackedFractionRange - 1));
}

// ProcessArea's integer and fractional parts of one axis' sPos, packed.
// floor_and_subsample_fraction gives the SDK's (int32) floor (sPos) and
// (int32) ((sPos - sInt) * 32) by integer shifts.
inline Halide::Expr pack_exact_warp_position(ceyx_f64::Builder& b, ceyx_f64::Builder::F64 position) {
    static_assert(ceyx_exact_warp::kSubsamples == 32, "floor_and_subsample_fraction scales by 32");
    const ceyx_f64::Builder::WholeAndFraction parts = b.floor_and_subsample_fraction(position);
    return pack_exact_warp_tap(Halide::cast<int32_t>(parts.whole), Halide::cast<int32_t>(parts.fraction));
}

// GetSrcPixelPosition's rr = Min_real64 (diffNormSqr.v + diffNormSqr.h, 1.0) of
// output pixel (x, y), shared by the rectilinear and fisheye warps (row word
// pair 3 and column word pair 2 are the two diffNormSqr terms).
inline ceyx_f64::Builder::F64 exact_warp_radius_squared(ceyx_f64::Builder& b, Halide::Var x, Halide::Var y,
                                                         const ExactWarpBindings& in) {
    using F64 = ceyx_f64::Builder::F64;
    const F64 one{Halide::Internal::make_const(Halide::UInt(32), 0x3FF00000u),
                  Halide::Internal::make_const(Halide::UInt(32), 0u)};
    const F64 vertical_diff_norm_squared = ceyx_f64::Builder::from_bits(in.row(6, y), in.row(7, y));
    const F64 horizontal_diff_norm_squared = ceyx_f64::Builder::from_bits(in.col(4, x), in.col(5, x));
    return b.min_sdk(b.add(vertical_diff_norm_squared, horizontal_diff_norm_squared), one);
}

// Halide back end of df32_fast_position.h: binary32 Exprs, each operation in
// strict_float (the simplifier keeps it as written; see exact_warp_resample)
// and bound to a Let of `lets`.
struct HalideF32Ops {
    using F = Halide::Expr;
    using B = Halide::Expr;
    using I = Halide::Expr;
    using U = Halide::Expr;
    ceyx_f64::HalideOps* lets;
    F k(float v) const { return Halide::Expr(v); }
    I ki(int32_t v) const { return Halide::Expr(v); }
    U ku(uint32_t v) const { return Halide::Internal::make_const(Halide::UInt(32), v); }
    U small_word_key(F w) const {
        return bind((Halide::reinterpret(Halide::UInt(32), w) & ku(0x7fffffffu)) - ku(1u));
    }
    U umin(U a, U b) const { return bind(Halide::min(a, b)); }
    B ult(U a, U b) const { return a < b; }
    F add(F a, F b) const { return bind(Halide::strict_float(a + b)); }
    F sub(F a, F b) const { return bind(Halide::strict_float(a - b)); }
    F mul(F a, F b) const { return bind(Halide::strict_float(a * b)); }
    F floor(F a) const { return bind(Halide::floor(a)); }
    B lt(F a, F b) const { return a < b; }
    B le(F a, F b) const { return a <= b; }
    B eq(F a, F b) const { return a == b; }
    F sel(B c, F a, F b) const { return Halide::select(c, a, b); }
    I sel_i(B c, I a, I b) const { return Halide::select(c, a, b); }
    I to_i32(F a) const { return Halide::cast<int32_t>(a); }
    F bind(F v) const { return lets->bind_any(v); }
};

// The value `a` of ExactWarpSharedTerms::tap from both axes' subsample bins
// (bin >= 0 when proved): kFastTapUndecided when the kernel is not the radial
// one, an axis' bin is not proved, or a bin offset exceeds kFastTapOffsetLimit.
inline Halide::Expr exact_warp_fast_tap_from_bins(ceyx_f64::Builder& lets, Halide::Var x, Halide::Var y,
                                                  const ExactWarpBindings& in, Halide::Expr bin_h,
                                                  Halide::Expr bin_v) {
    using Halide::Expr;
    namespace ew = ceyx_exact_warp;
    // bin >= 0 when proved, so -1 gives an offset past the limit.
    static_assert(ew::kSubsamples == 32, "the bin is (sInt << 5) | sFct");
    const Expr offset_h = lets.ops.bind_any(Halide::select(bin_h >= 0, bin_h - 32 * (x + in.origin_x), INT32_MIN / 2));
    const Expr offset_v = lets.ops.bind_any(Halide::select(bin_v >= 0, bin_v - 32 * (y + in.origin_y), INT32_MIN / 2));
    const Expr decided = in.mode == ew::kModeRadial && Halide::abs(offset_h) <= kFastTapOffsetLimit &&
                         Halide::abs(offset_v) <= kFastTapOffsetLimit;
    // The clamps change nothing where decided; they keep the other lane's
    // arithmetic free of signed overflow.
    auto limited = [](Expr offset) { return Halide::clamp(offset, -kFastTapOffsetLimit, kFastTapOffsetLimit); };
    return lets.wrap(
        Halide::select(decided, limited(offset_h) * 65536 + (limited(offset_v) & 0xFFFF), kFastTapUndecided));
}

// The pure value of ExactWarpSharedTerms::fast_tap. An identity plane (radial
// coefficients (1, 0, 0, 0)) takes the host's per-column and per-row bins
// (dng_warp_halide.cpp buildExactWarpInputs), with no bound involved; any
// other plane gets -1 (kFastTapUndecided) here and the double-f32 value from
// the update (exact_rectilinear_radial_fast_tap_applies).
inline Halide::Expr exact_rectilinear_identity_fast_tap(Halide::Var x, Halide::Var y, Halide::Var c,
                                                         const ExactWarpBindings& in) {
    namespace ew = ceyx_exact_warp;
    ceyx_f64::Builder lets;
    const Halide::Expr identity = in.param(ew::kFastIdentityWord + c) != 0;
    const Halide::Expr bin_h = Halide::select(identity, Halide::cast<int32_t>(in.col(ew::kColIdentityBinWord, x)), -1);
    const Halide::Expr bin_v = Halide::select(identity, Halide::cast<int32_t>(in.row(ew::kRowIdentityBinWord, y)), -1);
    return exact_warp_fast_tap_from_bins(lets, x, y, in, bin_h, bin_v);
}

// Where fast_tap's update runs: a radial kernel, a plane that is not an
// identity plane, and the fast path on for this image (host word
// kFastAllowedWord: the host proved the bound). One value per plane, so the
// branch is the same for every thread.
inline Halide::Expr exact_rectilinear_radial_fast_tap_applies(Halide::Var c, const ExactWarpBindings& in) {
    namespace ew = ceyx_exact_warp;
    return in.param(ew::kFastIdentityWord + c) == 0 && in.param(ew::kFastAllowedWord) != 0 &&
           in.mode == ew::kModeRadial;
}

// The double-f32 fast path of the radial branch (df32_fast_position.h), the
// value `a` of ExactWarpSharedTerms::tap where
// exact_rectilinear_radial_fast_tap_applies holds.
inline Halide::Expr exact_rectilinear_radial_fast_tap(Halide::Var x, Halide::Var y, Halide::Var c,
                                                       const ExactWarpBindings& in) {
    using Halide::Expr;
    namespace ew = ceyx_exact_warp;
    using DF = ceyx_df32::DoubleF32<HalideF32Ops>;
    ceyx_f64::Builder lets;
    DF d{HalideF32Ops{&lets.ops}};
    auto f32 = [](Expr bits) { return Halide::reinterpret(Halide::Float(32), Halide::cast<uint32_t>(bits)); };
    auto row = [&](int i) {
        return DF::DW{f32(in.row(ew::kRowFastWord + 2 * i, y)), f32(in.row(ew::kRowFastWord + 2 * i + 1, y))};
    };
    auto col = [&](int i) {
        return DF::DW{f32(in.col(ew::kColFastWord + 2 * i, x)), f32(in.col(ew::kColFastWord + 2 * i + 1, x))};
    };
    auto param = [&](Expr word) { return DF::DW{f32(in.param(word)), f32(in.param(word + 1))}; };
    const DF::DW diff_v = row(0), sqr_v = row(1), diff_h = col(0), sqr_h = col(1);
    Expr plane_base = ew::kFastWordOffset + c * ew::kFastPlaneWords;
    const DF::DW k[4] = {param(plane_base), param(plane_base + 2), param(plane_base + 4), param(plane_base + 6)};
    const DF::DW center_h = param(ew::kFastCenterWord), center_v = param(ew::kFastCenterWord + 2);
    const Expr low = f32(in.param(ew::kFastLowWord)), high = f32(in.param(ew::kFastHighWord));

    const Expr center_bin_h = Halide::cast<int32_t>(in.param(ew::kFastCenterBinWord));
    const Expr center_bin_v = Halide::cast<int32_t>(in.param(ew::kFastCenterBinWord + 1));
    const DF::Bins fast =
        d.radial_bins(sqr_v, sqr_h, k, center_h, diff_h, center_v, diff_v, center_bin_h, center_bin_v, low, high);
    return exact_warp_fast_tap_from_bins(lets, x, y, in, fast.h, fast.v);
}

// The SDK clip tile of pixel (x, y): its index per column and row is a host word.
inline void define_exact_warp_clip_window(ExactWarpSharedTerms& terms, Halide::Var x, Halide::Var y,
                                          const ExactWarpBindings& in) {
    namespace ew = ceyx_exact_warp;
    Halide::Expr tile_x = Halide::cast<int32_t>(in.col(ew::kColTileWord, x));
    Halide::Expr tile_y = Halide::cast<int32_t>(in.row(ew::kRowTileWord, y));
    terms.clip_window(x, y) = Halide::Tuple(in.tile_bounds(0, tile_x, tile_y), in.tile_bounds(1, tile_x, tile_y),
                                            in.tile_bounds(2, tile_x, tile_y), in.tile_bounds(3, tile_x, tile_y));
}

// GetSrcPixelPosition's real64 path (every branch) as two loops instead of
// one straight chain, with the same real64 operations on the same operands in
// the same order as the SDK:
//   radial_ratio: t = k3, then t = k2, k1, k0 + rr * t (three iterations)
//                 = k0 + rr * (k1 + rr * (k2 + rr * k3)); the radial and
//                 combined branches.
//   position:     sPos of axis 0 (h) or 1 (v), then (int32) floor and the
//                 subsample fraction, packed. Per branch:
//                   radial       center + diff * ratio
//                   tangential   center + (diff + radius * tan)  (v: (radius * tan_v) * scale_v_inv)
//                   combined     center + radius * (norm * ratio + tan)  (v: tan_v * scale_v_inv)
//                 with EvaluateTangential's tan_v = kt0 * (rr + 2 dvdv) + (2 kt1 * norm_h) * scaled_v
//                 and tan_h = kt1 * (rr + 2 dhdh) + (2 kt0 * norm_h) * scaled_v.
// rr is radius_squared (the operations of the chain's own rr). The loops emit
// the integer-emulated multiply, add and pack once each per branch, where the
// chain emitted them once per axis: Halide lowers each element of the tap
// Tuple as its own expression, so a chain feeding both elements ran rr and the
// polynomial twice. Those operations are most of an exact-warp kernel's
// SPIR-V, and the first pipeline compile of a kernel grows with its size.
// The kernel specialization on the branch keeps one operand of the branch select.
// Both loops run only where the fast path did not decide: each update's RDom
// carries that predicate, so the kernel branches around them (a Func computed
// at the tap's update would otherwise be produced for every pixel).
inline void define_exact_warp_position_loops(ExactWarpSharedTerms& terms, Halide::Var x, Halide::Var y,
                                             Halide::Var c, Halide::Var axis, const ExactWarpBindings& in) {
    using Halide::Expr;
    namespace ew = ceyx_exact_warp;
    using Builder = ceyx_f64::Builder;
    using F64 = Builder::F64;
    Expr plane_base = c * ew::kPlaneWords;
    auto plane_word = [&](Expr word) { return in.param(plane_base + word); };
    auto plane = [&](int i) { return Builder::from_bits(plane_word(2 * i), plane_word(2 * i + 1)); };
    auto global = [&](int i) {
        return Builder::from_bits(in.param(ew::kGlobalWordOffset + 2 * i),
                                  in.param(ew::kGlobalWordOffset + 2 * i + 1));
    };
    auto row = [&](int i) { return Builder::from_bits(in.row(2 * i, y), in.row(2 * i + 1, y)); };
    auto col = [&](int i) { return Builder::from_bits(in.col(2 * i, x), in.col(2 * i + 1, x)); };
    const Expr undecided = terms.fast_tap(x, y, c) == kFastTapUndecided;
    {
        terms.radial_ratio(x, y, c) = Halide::Tuple(Halide::cast<uint32_t>(plane_word(6)),
                                                    Halide::cast<uint32_t>(plane_word(7)));
        Halide::RDom step(0, 3, "exact_warp_radial_step");
        // The tangential branch reads no ratio. Without the mode in the
        // predicate its kernel would keep the loop behind a run-time flag.
        step.where(undecided && in.mode != ew::kModeTangential);
        // Iteration i adds k(2 - i): plane words 4 - 2i and 5 - 2i.
        const F64 k = Builder::from_bits(plane_word(4 - 2 * step.x), plane_word(5 - 2 * step.x));
        const F64 t = Builder::from_bits(terms.radial_ratio(x, y, c)[0], terms.radial_ratio(x, y, c)[1]);
        const F64 rr = Builder::from_bits(terms.radius_squared(x, y)[0], terms.radius_squared(x, y)[1]);
        Builder b;
        const F64 next = b.add(k, b.mul(rr, t));
        terms.radial_ratio(x, y, c) = Halide::Tuple(b.wrap(next.hi), b.wrap(next.lo));
    }
    {
        terms.position(x, y, c, axis) = 0;
        Halide::RDom once(0, 1, "exact_warp_radial_once");
        once.where(undecided);
        const Expr horizontal = axis == 0;
        auto by_axis = [&](F64 h, F64 v) {
            return F64{Halide::select(horizontal, h.hi, v.hi), Halide::select(horizontal, h.lo, v.lo)};
        };
        auto by_branch = [&](F64 radial, F64 tangential, F64 combined) {
            const Expr is_radial = in.mode == ew::kModeRadial;
            const Expr is_tangential = in.mode == ew::kModeTangential;
            return F64{Halide::select(is_radial, radial.hi, is_tangential, tangential.hi, combined.hi),
                       Halide::select(is_radial, radial.lo, is_tangential, tangential.lo, combined.lo)};
        };
        // Row word pairs: 0 diff_v, 1 norm_v, 2 scaled_v, 4 rr + 2 dvdv addend (sqr2_v);
        // column word pairs: 0 diff_h, 1 norm_h, 3 sqr2_h.
        const F64 diff = by_axis(col(0), row(0));
        const F64 norm_h = col(1);
        const F64 norm = by_axis(norm_h, row(1));
        const F64 scaled_v = row(2);
        const F64 center = by_axis(global(0), global(1));
        const F64 radius = global(2), scale_v_inv = global(3);
        // tan_h: kt1 (plane pair 5), 2 kt0 (pair 6); tan_v: kt0 (pair 4), 2 kt1 (pair 7).
        const F64 kt_axis = by_axis(plane(5), plane(4));
        const F64 kt_cross_twice = by_axis(plane(6), plane(7));
        const F64 ratio = Builder::from_bits(terms.radial_ratio(x, y, c)[0], terms.radial_ratio(x, y, c)[1]);
        const F64 rr = Builder::from_bits(terms.radius_squared(x, y)[0], terms.radius_squared(x, y)[1]);
        Builder b;
        const F64 tangential_sum = b.add(rr, by_axis(col(3), row(4)));
        const F64 tan = b.add(b.mul(kt_axis, tangential_sum), b.mul(b.mul(kt_cross_twice, norm_h), scaled_v));
        const F64 radius_tan = b.mul(radius, tan);
        const F64 tangential_offset = b.add(diff, by_axis(radius_tan, b.mul(radius_tan, scale_v_inv)));
        const F64 combined_offset =
            b.mul(radius, b.add(b.mul(norm, ratio), by_axis(tan, b.mul(tan, scale_v_inv))));
        const F64 offset = by_branch(b.mul(diff, ratio), tangential_offset, combined_offset);
        // once.x (= 0) ties the update to the RDom and so to its predicate.
        terms.position(x, y, c, axis) = b.wrap(pack_exact_warp_position(b, b.add(center, offset))) + once.x;
    }
}

inline void define_exact_warp_shared_terms(ExactWarpSharedTerms& terms, Halide::Var x, Halide::Var y,
                                           Halide::Var c, const ExactWarpBindings& in) {
    using Builder = ceyx_f64::Builder;
    using F64 = Builder::F64;
    {
        Builder b;
        const F64 rr = exact_warp_radius_squared(b, x, y, in);
        terms.radius_squared(x, y) = Halide::Tuple(b.wrap(rr.hi), b.wrap(rr.lo));
    }
    define_exact_warp_clip_window(terms, x, y, in);
    {
        // The fast path, then the real64 path where it did not decide. The
        // double-f32 chain runs only on the planes that read it: an RDom
        // `where`, so a real branch, not a select that computes both sides.
        terms.fast_tap(x, y, c) = exact_rectilinear_identity_fast_tap(x, y, c, in);
        Halide::RDom radial_plane(0, 1, "exact_warp_radial_plane");
        radial_plane.where(exact_rectilinear_radial_fast_tap_applies(c, in));
        // radial_plane.x (= 0) ties the update to the RDom and so to its predicate.
        terms.fast_tap(x, y, c) = exact_rectilinear_radial_fast_tap(x, y, c, in) + radial_plane.x;
        terms.fast_tap.update().never_partition_all();
        terms.tap(x, y, c) = Halide::Tuple(terms.fast_tap(x, y, c), kFastTapMarker);
        Halide::RDom fallback(0, 1, "exact_warp_fallback");
        fallback.where(terms.tap(x, y, c)[0] == kFastTapUndecided);
        Halide::Var axis("exact_warp_axis");
        define_exact_warp_position_loops(terms, x, y, c, axis, in);
        // fallback.x (= 0) ties the update to the RDom and so to its predicate.
        terms.tap(x, y, c) = Halide::Tuple(terms.position(x, y, c, 0) + fallback.x,
                                           terms.position(x, y, c, 1) + fallback.x);
        // At the tap's update, the step and axis loops serial; no loop
        // partitioning (it would split the loops at their selects).
        terms.radial_ratio.compute_at(terms.tap, fallback.x).never_partition_all();
        terms.radial_ratio.update().never_partition_all();
        terms.position.compute_at(terms.tap, fallback.x).bound(axis, 0, 2).never_partition_all();
        terms.position.update().never_partition_all();
    }
}

// Where a kernel computes the first tap: the fast path right before it, at the
// same loop level (the tap and the radial loops' predicates read it).
inline void schedule_exact_warp_tap(ExactWarpSharedTerms& terms, Halide::LoopLevel level) {
    terms.fast_tap.compute_at(level);
    terms.tap.compute_at(level);
}

// ProcessArea's first-tap position of output pixel (x, y) and channel c, in
// buffer coordinates, before clipping: base = (int32) floor(sPos) + offset -
// origin and fract = (int32) ((sPos - floor) * 32), per axis.
struct ExactWarpTap {
    Halide::Expr base_x, fract_x, base_y, fract_y;
};

// A scalar load `buffer(index)` through a Func wrapping an input buffer (the
// generator's `<buffer>_im`), widened to `lanes` adjacent words
// buffer(index .. index + lanes - 1) as one vector load. The buffer must have
// stride 1 and min 0 so the flattened index stays a dense ramp, and index must
// be a provable multiple of `lanes` for the SPIR-V and MSL back ends to emit
// one wide access.
inline Halide::Expr load_dense_lanes(const Halide::Expr& scalar_load, int lanes) {
    namespace Internal = Halide::Internal;
    const auto* wrapper_call = scalar_load.as<Internal::Call>();
    const Internal::Call* image_call = nullptr;
    Halide::Expr image_index;
    if (wrapper_call && wrapper_call->call_type == Internal::Call::Halide && wrapper_call->args.size() == 1) {
        const Internal::Function wrapper(wrapper_call->func);
        image_call = wrapper.values()[0].as<Internal::Call>();
        if (image_call && image_call->args.size() == 1) {
            image_index = Internal::substitute(wrapper.args()[0], wrapper_call->args[0], image_call->args[0]);
        }
    }
    if (!image_call || image_call->call_type != Internal::Call::Image || !image_index.defined()) {
        std::ostringstream message;
        message << "load_dense_lanes needs a one-dimensional input-buffer wrapper load, got " << scalar_load;
        throw std::logic_error(message.str());
    }
    // Call::make rejects a vector argument, so the vector load is built as the
    // IR Load StorageFlattening would produce. The index is a word offset into
    // the buffer (min 0, stride 1 are declared by the generators).
    return Internal::Load::make(image_call->type.with_lanes(lanes), image_call->name,
                                Internal::Ramp::make(image_index, 1, lanes), image_call->image, image_call->param,
                                Internal::const_true(lanes), Internal::ModulusRemainder(lanes, 0),
                                /*is_streaming=*/false);
}

// The bicubic factors of one resample phase, computed in the kernel from the
// closed form of ceyx_exact_warp (dng_warp_halide.h, checked against the SDK
// table on the host): column_taps[j] = K[fract.h][j], row_taps[i] =
// K[fract.v][i], scale = S[phase]. weight(i, j) is the SDK's weight of tap row
// i, column j: RN(RN(K[fract.h][j] * K[fract.v][i]) * S) in strict real32
// (dng_resample.cpp:372-392). Every value is exact in binary32, so no float
// mode can change it.
struct ExactWarpPhaseWeights {
    Halide::Expr column_taps[ceyx_exact_warp::kTaps];
    Halide::Expr row_taps[ceyx_exact_warp::kTaps];
    Halide::Expr scale;
    Halide::Expr weight(int row, int column) const {
        return Halide::strict_float(Halide::strict_float(column_taps[column] * row_taps[row]) * scale);
    }
};

// `phase` = fract.v * 32 + fract.h, already clamped to [0, 1023].
inline ExactWarpPhaseWeights exact_warp_phase_weights(ceyx_f64::Builder& b, const Halide::Expr& phase) {
    using Halide::Expr;
    namespace ew = ceyx_exact_warp;
    const Expr fraction_v = b.ops.bind_any(phase / ew::kSubsamples);
    const Expr fraction_h = b.ops.bind_any(phase % ew::kSubsamples);
    const Expr numerator_scale(std::ldexp(1.0f, -ew::kTapNumeratorShift));
    ExactWarpPhaseWeights weights;
    for (int tap = 0; tap < ew::kTaps; ++tap) {
        weights.column_taps[tap] = b.ops.bind_any(Halide::strict_float(
            Halide::cast<float>(ew::bicubicTapNumerator<Expr>(fraction_h, tap)) * numerator_scale));
        weights.row_taps[tap] = b.ops.bind_any(Halide::strict_float(
            Halide::cast<float>(ew::bicubicTapNumerator<Expr>(fraction_v, tap)) * numerator_scale));
    }
    const auto minimum = [](const Expr& a, const Expr& c) { return Halide::min(a, c); };
    const Expr key = b.ops.bind_any(ew::bicubicScaleKey<Expr>(fraction_v, fraction_h, minimum));
    weights.scale = b.ops.bind_any(
        Halide::select(ew::bicubicScaleIsReduced(key),
                       Halide::reinterpret(Halide::Float(32),
                                           Halide::Internal::make_const(Halide::UInt(32), ew::kReducedScaleBits)),
                       Expr(1.0f)));
    return weights;
}

// ProcessArea from the first tap on: clip, 4 x 4 real32 resample, Pin_real32,
// uint16 store (the pinned float itself for a float32 pixel).
inline Halide::Expr exact_warp_resample(ceyx_f64::Builder& b, Halide::Var x, Halide::Var y,
                                        Halide::Var c, const ExactWarpBindings& in,
                                        const ExactWarpTap& tap, const ExactWarpSharedTerms& terms) {
    using Halide::Expr;
    namespace ew = ceyx_exact_warp;
    auto uint32_constant = [](uint32_t value) { return Halide::Internal::make_const(Halide::UInt(32), value); };
    Expr base_x = tap.base_x, fract_x = tap.fract_x, base_y = tap.base_y, fract_y = tap.fract_y;

    // Clip to the clip window of the SDK tile holding this output pixel.
    Expr h_min = terms.clip_window(x, y)[0], h_max = terms.clip_window(x, y)[1];
    Expr v_min = terms.clip_window(x, y)[2], v_max = terms.clip_window(x, y)[3];
    Expr clipped_x = base_x < h_min || base_x > h_max;
    Expr clipped_y = base_y < v_min || base_y > v_max;
    base_x = b.ops.bind_any(Halide::clamp(base_x, h_min, h_max));
    base_y = b.ops.bind_any(Halide::clamp(base_y, v_min, v_max));
    fract_x = Halide::select(clipped_x, 0, fract_x);
    fract_y = Halide::select(clipped_y, 0, fract_y);
    // Weights32(sFct) = table + fract.v * rowStep + fract.h * colStep. A
    // fraction of 32 (sPos within 2^-48 below an integer, so the subtraction
    // rounds up to 1.0) reads the next phase like the SDK; the clamp only
    // guards the last entry, where the SDK reads past its table.
    // ponytail: that one unreachable-in-practice case is not reproduced.
    Expr phase = b.ops.bind_any(Halide::clamp(fract_y * ew::kSubsamples + fract_x, 0,
                                              ew::kSubsamples * ew::kSubsamples - 1));
    const ExactWarpPhaseWeights weights = exact_warp_phase_weights(b, phase);

    // total += w[j] * s[j], rows then columns. The SDK starts from +0.0f; the
    // uint16 sum starts from the first product, which differs only in the sign
    // of a zero total, ignored by every later non-zero addend and the uint16
    // store.
    // exp/vkstrict: native f32 ops, each wrapped in strict_float so the
    // simplifier keeps the SDK order; the Vulkan runtime fork decorates them
    // NoContraction and declares RTE/DenormPreserve (ceyx_spirv_strict_float.h).
    // A float32 pixel instead takes the emulated real32 multiply and add
    // (sdk_f32_exact.h f32_mul / f32_add, IEEE round-to-nearest with
    // subnormals): float samples and their products can be subnormal, which
    // a native GPU float op may flush to zero (Metal does). The weights are
    // never subnormal (non-zero taps are >= 2^-17 apart), so they stay native.
    // The float sum starts from +0.0f as the SDK's does: a float pixel is
    // stored as the pinned float itself, so the sign of a zero total (16
    // products of -0) must match.
    if (in.pixel == Halide::Float(32)) {
        Expr total_bits = uint32_constant(0);
        for (int i = 0; i < ew::kTaps; ++i) {
            for (int j = 0; j < ew::kTaps; ++j) {
                Expr weight_bits = b.ops.bind(Halide::reinterpret(Halide::UInt(32), weights.weight(i, j)));
                Expr sample_bits = b.ops.bind(Halide::cast<uint32_t>(in.sample(base_x + j, base_y + i, c)));
                Expr product = b.ops.bind(ceyx_f32::f32_mul(weight_bits, sample_bits));
                total_bits = b.ops.bind(ceyx_f32::f32_add(total_bits, product));
            }
        }
        Expr pinned =
            b.ops.bind(ceyx_f32::f32_pin_sdk(uint32_constant(0), total_bits, uint32_constant(ceyx_f32::kOne)));
        return Halide::reinterpret(Halide::Float(32), pinned);
    }
    const uint32_t inverse_range_bits = ceyx_f32::sdk_inverse_pixel_range_bits(in.pixel_range);
    Expr total;
    for (int i = 0; i < ew::kTaps; ++i) {
        for (int j = 0; j < ew::kTaps; ++j) {
            // SDK RefCopyArea16_R32 / RefCopyArea8_R32: scale * (real32) s,
            // one rounded f32 multiply.
            Expr scaled_sample =
                Halide::strict_float(Halide::cast<float>(in.sample(base_x + j, base_y + i, c)) *
                                     Halide::reinterpret(Halide::Float(32), uint32_constant(inverse_range_bits)));
            Expr s = Halide::reinterpret(Halide::Float(32), b.ops.bind(Halide::reinterpret(Halide::UInt(32), scaled_sample)));
            Expr product = Halide::strict_float(weights.weight(i, j) * s);
            total = total.defined() ? Halide::strict_float(total + product) : product;
        }
    }
    total = b.ops.bind(Halide::reinterpret(Halide::UInt(32), total));
    Expr pinned = b.ops.bind(ceyx_f32::f32_pin_sdk(uint32_constant(0), total, uint32_constant(ceyx_f32::kOne)));
    return ceyx_f32::f32_to_u16_sdk_store_range(pinned, in.pixel_range);
}

// `terms` must already be defined (define_exact_warp_shared_terms).
inline Halide::Expr build_exact_warp_expr(Halide::Var x, Halide::Var y, Halide::Var c,
                                          const ExactWarpBindings& in, const ExactWarpSharedTerms& terms) {
    namespace ew = ceyx_exact_warp;
    static_assert(ew::kPackedFractionRange == 1 << 6, "packed tap: 6 fraction bits");
    ceyx_f64::Builder b;
    // Resample offset and buffer coordinates of the packed tap.
    auto unpack = [&](Halide::Expr packed, Halide::Expr origin, Halide::Expr& base, Halide::Expr& fract) {
        packed = b.ops.bind_any(packed);
        base = (packed >> 6) + ew::kTapOffset - origin;
        fract = packed & (ew::kPackedFractionRange - 1);
    };
    ExactWarpTap tap;
    // The fast form (b == kFastTapMarker) rewritten as packed taps:
    // bin = offset + 32 * coordinate, packed = (bin >> 5) * 64 + (bin & 31).
    Halide::Expr a = b.ops.bind_any(terms.tap(x, y, c)[0]);
    Halide::Expr second = b.ops.bind_any(terms.tap(x, y, c)[1]);
    Halide::Expr fast = second == kFastTapMarker;
    Halide::Expr bin_h = (a >> 16) + 32 * (x + in.origin_x);
    Halide::Expr bin_v = ((a & 0xFFFF) ^ 0x8000) - 0x8000 + 32 * (y + in.origin_y);
    auto repack = [](Halide::Expr bin) { return (bin >> 5) * ew::kPackedFractionRange + (bin & 31); };
    unpack(Halide::select(fast, repack(bin_h), a), in.origin_x, tap.base_x, tap.fract_x);
    unpack(Halide::select(fast, repack(bin_v), second), in.origin_y, tap.base_y, tap.fract_y);
    return b.wrap(exact_warp_resample(b, x, y, c, in, tap, terms));
}

// Defines `terms` and output(x, y, c) = the exact warp: what a generator calls.
// Defining a Func runs Halide's recursive IR passes (common subexpression
// elimination in Function::define_update) over the whole Let chain of the
// real64 tap, one stack frame per Let: more than 256 KiB of stack on macOS
// arm64, more than the 1 MiB main-thread stack of Windows. Halide runs
// lowering and codegen on its own stack of get_compiler_stack_size() bytes
// (32 MiB, every OS) through run_with_large_stack; the definitions go
// through the same call, so no platform depends on its main-thread stack.
inline void define_exact_warp(Halide::Func output, Halide::Var x, Halide::Var y, Halide::Var c,
                              const ExactWarpBindings& in, ExactWarpSharedTerms& terms) {
    Halide::Internal::run_with_large_stack([&] {
        define_exact_warp_shared_terms(terms, x, y, c, in);
        output(x, y, c) = build_exact_warp_expr(x, y, c, in, terms);
    });
}

// ---------------------------------------------------------------------------
// The DNG SDK's WarpFisheye, bit for bit. The SDK runs the WarpRectilinear
// filter (dng_filter_warp) on the radial-only branch of GetSrcPixelPosition
// (dng_warp_params_fisheye::IsTanNOP is always true) with the fisheye ratio
// (dng_warp_params_fisheye::EvaluateRatio and Evaluate,
// dng_lens_correction.cpp):
//   ratio = rr < 1e-12 ? 1 : Evaluate (r) / r,  r = sqrt (rr),
//   Evaluate (r) = t * (K0 + t2 * (K1 + t2 * (K2 + t2 * K3))),
//   t = atan (r) (the vendored fdlibm), t2 = t * t,
// then sPos = center + diff * ratio, all in real64 (sdk_f64_exact.h). The
// clip, resample and store are the rectilinear warp's (build_exact_warp_expr);
// the first tap is always the packed real64 form, never the double-f32 fast
// form (rectilinear only). Argument words: the rectilinear warp's
// (include/dng_warp_halide.h); the kernel reads the K0..K3 plane words, the
// centre, the row and column diff / diffNormSqr words and the clip tiles.
//
// `radius` and `angle` depend on the pixel only (the SDK computes them again
// for every plane, with the same operations on the same values); the GPU
// schedule computes them once per thread, before the plane loop. Separate
// Funcs keep each Let chain short (sdk_f64_exact.h compile time note).
// ---------------------------------------------------------------------------
struct ExactFisheyeTerms {
    Halide::Func radius{"exact_fisheye_radius"};  // rr, r = sqrt (rr)
    Halide::Func angle{"exact_fisheye_angle"};    // t = atan (r)
};

inline void define_exact_fisheye_warp(Halide::Func output, Halide::Var x, Halide::Var y, Halide::Var c,
                                      const ExactWarpBindings& in, ExactWarpSharedTerms& terms,
                                      ExactFisheyeTerms& fisheye) {
    namespace ew = ceyx_exact_warp;
    using Builder = ceyx_f64::Builder;
    using F64 = Builder::F64;
    auto uint32_constant = [](uint32_t value) { return Halide::Internal::make_const(Halide::UInt(32), value); };
    auto constant64 = [&](double value) {
        uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return F64{uint32_constant(static_cast<uint32_t>(bits >> 32)), uint32_constant(static_cast<uint32_t>(bits))};
    };
    auto row = [&](int i) { return Builder::from_bits(in.row(2 * i, y), in.row(2 * i + 1, y)); };
    auto col = [&](int i) { return Builder::from_bits(in.col(2 * i, x), in.col(2 * i + 1, x)); };
    auto global = [&](int i) {
        return Builder::from_bits(in.param(ew::kGlobalWordOffset + 2 * i),
                                  in.param(ew::kGlobalWordOffset + 2 * i + 1));
    };
    const F64 one = constant64(1.0);
    Halide::Internal::run_with_large_stack([&] {
        define_exact_warp_clip_window(terms, x, y, in);
        {
            Builder b;
            const F64 rr = b.bind(exact_warp_radius_squared(b, x, y, in));
            const F64 r = b.sqrt(rr);
            fisheye.radius(x, y) = Halide::Tuple(b.wrap(rr.hi), b.wrap(rr.lo), b.wrap(r.hi), b.wrap(r.lo));
        }
        {
            Builder b;
            const F64 r = Builder::from_bits(fisheye.radius(x, y)[2], fisheye.radius(x, y)[3]);
            const F64 t = b.atan(r);
            fisheye.angle(x, y) = Halide::Tuple(b.wrap(t.hi), b.wrap(t.lo));
        }
        {
            Builder b;
            const F64 rr = Builder::from_bits(fisheye.radius(x, y)[0], fisheye.radius(x, y)[1]);
            const F64 r = Builder::from_bits(fisheye.radius(x, y)[2], fisheye.radius(x, y)[3]);
            const F64 t = b.bind(Builder::from_bits(fisheye.angle(x, y)[0], fisheye.angle(x, y)[1]));
            const Halide::Expr plane_base = c * ew::kPlaneWords;
            auto plane = [&](int i) {
                return Builder::from_bits(in.param(plane_base + 2 * i), in.param(plane_base + 2 * i + 1));
            };
            const F64 t2 = b.mul(t, t);
            F64 sum = b.add(plane(2), b.mul(t2, plane(3)));
            sum = b.add(plane(1), b.mul(t2, sum));
            sum = b.add(plane(0), b.mul(t2, sum));
            const F64 evaluated = b.mul(t, sum);
            const F64 quotient = b.div(evaluated, r);
            const Halide::Expr near_centre = b.lt(rr, constant64(ew::kFisheyeRatioEpsilon));
            const F64 ratio = b.bind(F64{Halide::select(near_centre, one.hi, quotient.hi),
                                         Halide::select(near_centre, one.lo, quotient.lo)});
            // dSrc = diff * ratio; sPos = center + dSrc.
            const F64 src_h = b.add(global(0), b.mul(col(0), ratio));
            const F64 src_v = b.add(global(1), b.mul(row(0), ratio));
            terms.tap(x, y, c) = Halide::Tuple(b.wrap(pack_exact_warp_position(b, src_h)),
                                               b.wrap(pack_exact_warp_position(b, src_v)));
        }
        output(x, y, c) = build_exact_warp_expr(x, y, c, in, terms);
    });
}

// Inclusive bounds of the region of the demosaiced frame the bicubic taps of
// one dispatch read (dng_warp_halide.h exactWarpTapRegion; the whole frame for
// an unsegmented dispatch).
struct ExactWarpTapRegionExpressions {
    Halide::Expr x_min, x_max, y_min, y_max;
};

// The ONE bilinear-demosaic frame + exact WarpRectilinear, shared by
// dng_demosaic_warp (the warp is the kernel output) and the fused DNG render
// kernels (the warp is read per output pixel by the colour body), so the
// scaled and unscaled DNG routes cannot decode differently. Func names are
// part of the emitted IR: keep them.
struct ExactWarpDemosaicFrame {
    Halide::Func demosaic{"demosaic"};
    Halide::Func demosaic_local{"demosaic_local"};
    Halide::Func rgb_clamped{"rgb_clamped"};
    ExactWarpSharedTerms shared_terms;

    // Defines output(x, y, c) = the exact warp of the demosaiced mosaic.
    // `bindings` carries everything but `sample`, which this sets to the
    // clamped frame. mosaic_width/height are the FULL mosaic extents: the host
    // may bind a row/column crop of the mosaic (segmented dispatch), so the
    // CFA edge wrap must not use the bound buffer's extent.
    template <typename MosaicInput>
    void define(Halide::Func output, Halide::Var x, Halide::Var y, Halide::Var c,
                MosaicInput& mosaic, Halide::Expr red_x, Halide::Expr red_y,
                Halide::Expr mosaic_width, Halide::Expr mosaic_height,
                const ExactWarpTapRegionExpressions& tap_region, ExactWarpBindings bindings) {
        using namespace Halide;
        auto cfa_sample = [&](Expr sample_x, Expr sample_y) {
            Expr mosaic_x = map_repeat_coord(sample_x, mosaic_width);
            Expr mosaic_y = map_repeat_coord(sample_y, mosaic_height);
            return mosaic(mosaic_x, mosaic_y);
        };
        Expr frame_value = build_demosaic_expr(x, y, c, cfa_sample, red_x, red_y);
        demosaic(x, y, c) = frame_value;
        // Local-origin view of the tap region: the materialized frame covers
        // only [x_min, x_max] x [y_min, y_max] and its allocation min stays
        // literal 0 (see the W6 H6 note in schedule_frame()). CFA parity still
        // uses absolute coordinates.
        demosaic_local(x, y, c) = demosaic(x + tap_region.x_min, y + tap_region.y_min, c);
        // The demosaiced image clamped to the tap region (equal to the clamp
        // to the whole frame, the SDK's edge_repeat read: see warpTapRect).
        // A uint16 frame widens to int32; a float32 frame (float mosaic) is
        // carried as its bits and selects the warp's float branch, as the
        // SDK warps a float Stage 3 unscaled.
        Expr frame_sample = demosaic_local(clamp(x, tap_region.x_min, tap_region.x_max) - tap_region.x_min,
                                           clamp(y, tap_region.y_min, tap_region.y_max) - tap_region.y_min,
                                           clamp(c, 0, 2));
        const bool float_frame = frame_value.type() == Float(32);
        rgb_clamped(x, y, c) = float_frame ? reinterpret(UInt(32), frame_sample) : cast<int32_t>(frame_sample);
        bindings.pixel = frame_value.type();
        bindings.sample = [&](Expr sample_x, Expr sample_y, Expr sample_channel) {
            return rgb_clamped(sample_x, sample_y, sample_channel);
        };
        define_exact_warp(output, x, y, c, bindings, shared_terms);
    }

    // The frame once per dispatch.
    void schedule_frame(const Halide::Target& target) {
        Halide::Var x("x"), y("y"), c("c");
        if (target.has_gpu_feature()) {
            // [W1 materialization] compute_root demosaic into a 3D device buffer so
            // the bicubic warp samples a precomputed plane instead of running the
            // 144 gather/px demosaic per tap.
            // [W6 H6 fix] align_bounds(x/y, 8, 0) forces this materialized allocation's
            // buffer min to literal 0 (no halo-derived min expression). The default
            // TailStrategy otherwise emits a non-trivial min (max(min(src.ext,8),1)+-8
            // form) that Vulkan/Adreno mishandles as a buffer-head device base offset,
            // corrupting the first rows of the R plane.
            // vectorize(c): one stored value for the three channels, so the CFA
            // parity, edge wrap and 9 mosaic loads are computed once per pixel
            // (unroll(c) gave three stores, each re-deriving them: 23 loads).
            Halide::Var frame_x_outer("dxo"), frame_y_outer("dyo"), frame_x_inner("dxi"),
                frame_y_inner("dyi");
            demosaic_local.compute_root()
                    .bound(c, 0, 3)
                    .reorder(c, x, y)
                    .align_bounds(x, 8, 0)
                    .align_bounds(y, 8, 0)
                    .gpu_tile(x, y, frame_x_outer, frame_y_outer, frame_x_inner, frame_y_inner, 8, 8)
                    .vectorize(c);
        } else {
            demosaic.compute_root()
                    .bound(c, 0, 3)
                    .reorder(c, x, y)
                    .split(y, Halide::Var("dyo"), Halide::Var("dyi"), 32)
                    .parallel(Halide::Var("dyo"))
                    .vectorize(x, 8);
        }
    }

    // The per-pixel warp terms at `pixel_loop` of `consumer`: on GPU once per
    // pixel for all three channels, in the thread's registers. The first tap
    // (fast path, then the real64 branch) is computed on GPU in each
    // iteration of `channel_consumer`'s serial channel loop c, just before
    // that channel's resample: no channel's tap stays live across the others,
    // and the exact-warp body exists once in the kernel, not once per channel
    // (an unrolled channel loop tripled the SPIR-V, and the first pipeline
    // compile of the radial dng_demosaic_warp kernel took 0.93 s on Adreno).
    void schedule_pixel_terms(const Halide::Target& target, Halide::Func consumer,
                              Halide::Var pixel_loop, Halide::Func channel_consumer) {
        Halide::Var c("c");
        if (target.has_gpu_feature()) {
            shared_terms.radius_squared.compute_at(consumer, pixel_loop);
            shared_terms.clip_window.compute_at(consumer, pixel_loop);
            schedule_exact_warp_tap(shared_terms, Halide::LoopLevel(channel_consumer, c));
        } else {
            schedule_exact_warp_tap(shared_terms, Halide::LoopLevel(consumer, pixel_loop));
        }
    }

    // Loop partitioning would search the exact-arithmetic expression for
    // boundary conditions; it finds none worth splitting and does not finish
    // in minutes. One kernel per SDK branch (GetSrcPixelPosition), chosen at
    // run time.
    static void schedule_warp_mode_kernels(Halide::Func output, Halide::Expr warp_mode) {
        output.never_partition_all();
        output.specialize(warp_mode == ceyx_exact_warp::kModeRadial);
        output.specialize(warp_mode == ceyx_exact_warp::kModeTangential);
    }
};

// ExactWarpBindings over the generator Inputs that carry the warp arguments
// (argument words: ceyx_exact_warp in include/dng_warp_halide.h), `sample`
// left to ExactWarpDemosaicFrame::define.
template <typename ParamsInput, typename TermsInput, typename TileBoundsInput>
inline ExactWarpBindings bind_exact_warp_inputs(ParamsInput& params, TermsInput& row_terms,
                                                TermsInput& column_terms,
                                                TileBoundsInput& tile_bounds,
                                                Halide::Expr warp_mode, Halide::Expr origin_x,
                                                Halide::Expr origin_y) {
    using Halide::Expr;
    // The host binds these buffers whole, from element 0, on every dispatch
    // (dng_warp_halide.cpp; fixed bindings, never cropped). Stating that
    // origin removes the origin arguments and their subtractions from every
    // read: Halide 22 keeps all kernel arguments live for the whole kernel, and
    // on Mali the extra registers spilled to the per-thread stack, which sets
    // the size of the device-wide stack pool kept until device release.
    params.dim(0).set_min(0);
    row_terms.dim(0).set_min(0);
    row_terms.dim(1).set_min(0);
    column_terms.dim(0).set_min(0);
    column_terms.dim(1).set_min(0);
    tile_bounds.dim(1).set_min(0);
    tile_bounds.dim(2).set_min(0);
    ExactWarpBindings bindings;
    bindings.param = [&params](Expr word) { return params(word); };
    bindings.row = [&row_terms](int word, Expr row) { return row_terms(word, row); };
    bindings.col = [&column_terms](int word, Expr column) { return column_terms(word, column); };
    // The host already clamps the tile indices into the grid; the clamp here only
    // gives Halide the bound of tile_bounds dims 1 and 2.
    bindings.tile_bounds = [&tile_bounds](int kind, Expr tile_x, Expr tile_y) {
        return tile_bounds(kind, clamp(tile_x, 0, tile_bounds.dim(1).extent() - 1),
                           clamp(tile_y, 0, tile_bounds.dim(2).extent() - 1));
    };
    bindings.mode = warp_mode;
    bindings.origin_x = origin_x;
    bindings.origin_y = origin_y;
    return bindings;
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
// No loop partitioning on GPU: the tile tail split partitioned the thread
// loops into an interior and two edge copies, each with the whole body, so the
// kernel carried the colour body three times (SPIR-V size, first-use pipeline
// compile; and, in the fused X-Trans kernel, spills that set the Mali
// per-thread stack). One guarded copy computes the same values.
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
        dst.never_partition_all();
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
