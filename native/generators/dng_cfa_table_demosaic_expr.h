#ifndef CEYX_DNG_CFA_TABLE_DEMOSAIC_EXPR_H
#define CEYX_DNG_CFA_TABLE_DEMOSAIC_EXPR_H

// One table-driven CFA demosaic expression for every rectangular CFA the DNG
// SDK interpolates bilinearly (2x2 Bayer, 2x2 four-colour, 6x6 X-Trans, any
// repeat up to 8x8): the SDK's dng_bilinear_interpolator::Interpolate
// (dng_mosaic_info.cpp) with its per-phase kernels supplied as a table
// (native/include/dng_cfa_interpolation_table.h, DngCfaInterpolationTable).
//   uint16:  RefBilinearRow16 (dng_reference.cpp): total = 128, then
//            total += pixel * weight16 in uint32, result total >> 8.
//   float32: RefBilinearRow32 (dng_reference.cpp): total = 0.0f, then
//            total += pixel * weight32 for the first `count` taps in table
//            order, with the integer-emulated real32 operations of
//            sdk_f32_exact.h; no clamp, no scale.
// One body for every archive; the generator parameters `period` (0 = runtime
// pattern size, 2, 6) and `slots` (tap slots evaluated per phase and plane)
// only fold constants.

#include <sstream>
#include <vector>

#include "Halide.h"
#include "dng_halide_utils.h"
#include "sdk_f32_exact.h"
#include "sdk_f64_exact.h"

namespace ceyx_cfa_table {

// DngCfaInterpolationTable limits (SDK dng_bilinear_kernel::kMaxCount and
// kMaxCFAPattern). The SDK reads each tile with a halo of the pattern size
// (dng_mosaic_info.cpp, srcTile grown by fCFAPatternSize), so a tap offset is
// at most the pattern size per axis.
constexpr int kMaximumTaps = 8;
constexpr int kMaximumPatternSize = 8;
// Taps buffer (word, tap, plane, phase): word 0 is the packed tap
// (dx + 16) | (dy + 16) << 5 | weight16 << 10; word 1 is the SDK real32
// weight bits (weight16 / 256, dng_bilinear_kernel::Finalize) made on the host.
constexpr int kTapWordPacked = 0;
constexpr int kTapWordWeightBits = 1;
constexpr int kTapWords = 2;
constexpr int kOffsetBias = 16;
constexpr int kOffsetFieldMask = 31;
constexpr int kVerticalOffsetShift = 5;
constexpr int kWeight16Shift = 10;
constexpr int kWeight16Mask = 511;
// Period-2 table scalars: packed | active << 19 (active = tap < count), index
// ((phase * kScalarPlanes + plane) * slots + tap).
constexpr int kScalarActiveShift = 19;
constexpr int kScalarPlanes = 4;
constexpr uint32_t kUint16RoundingOffset = 128;
constexpr uint32_t kUint16WeightShift = 8;

// SDK edge_repeat with a period of the pattern size (dng_image::Get, the
// srcImage.Get call of the interpolator): map_repeat_coord_n with a runtime
// period.
// ponytail: same arithmetic as map_repeat_coord_n (dng_halide_utils.h), which
// takes a compile-time period; one helper once that header may take an Expr.
inline Halide::Expr map_repeat_coord_period(Halide::Expr coord, Halide::Expr size, Halide::Expr period) {
    Halide::Expr repeat = Halide::min(period, size);
    Halide::Expr start = size - repeat;
    Halide::Expr base = Halide::select(coord < 0, 0, start);
    return Halide::select(coord < 0 || coord >= size, base + (coord - base) % repeat, coord);
}

// Pattern sizes, phase and the edge-map condition of one archive.
struct CfaTableShape {
    Halide::Expr columns;
    Halide::Expr rows;
    Halide::Expr phase;
    // size >= period on both axes: a tap coordinate x + dx with |dx| <= period
    // then maps without a division (map_repeat_coord_period gives the same
    // value there). The generator specializes on this Expr before gpu_tile.
    Halide::Expr edge_fast;
    int offset_limit;  // |dx|, |dy| <= offset_limit by the table contract
};

inline CfaTableShape cfa_table_shape(int period, Halide::Expr x, Halide::Expr y, Halide::Expr pattern_columns,
                                     Halide::Expr pattern_rows, Halide::Expr width, Halide::Expr height) {
    CfaTableShape shape;
    if (period == 0) {
        // The pattern sizes are 1..8 by the table's contract; the promise lets
        // bounds inference size the table reads and emits no code.
        shape.columns = Halide::unsafe_promise_clamped(pattern_columns, 1, kMaximumPatternSize);
        shape.rows = Halide::unsafe_promise_clamped(pattern_rows, 1, kMaximumPatternSize);
        // x, y >= 0 and the divisor is a runtime value: a 32-bit division on every
        // backend (a constant divisor would lower through a 64-bit multiply on Vulkan).
        shape.phase = (y % shape.rows) * shape.columns + x % shape.columns;
        shape.offset_limit = kMaximumPatternSize;
    } else if (period == 2) {
        shape.columns = shape.rows = Halide::Expr(period);
        // A power-of-two modulo lowers to a bit mask.
        shape.phase = (y % period) * period + x % period;
        shape.offset_limit = period;
    } else if (period == 6) {
        shape.columns = shape.rows = Halide::Expr(period);
        shape.phase = modulo_six_nonnegative(y) * period + modulo_six_nonnegative(x);
        shape.offset_limit = period;
    } else {
        std::ostringstream message;
        message << "cfa_table_shape: period must be 0, 2 or 6, got " << period;
        throw Halide::CompileError(message.str());
    }
    shape.edge_fast = width >= shape.columns && height >= shape.rows;
    return shape;
}

}  // namespace ceyx_cfa_table

// taps: int32 Func (word, tap, plane, phase); counts: int32 Func (plane, phase);
// table_scalars: empty, or (period 2) the packed words with the active bit.
// phase (shape.phase) = phase_row * pattern_columns + phase_column, phase_row
// = y mod pattern_rows and phase_column = x mod pattern_columns in Stage 2
// image coordinates (dng_mosaic_info.cpp Interpolate: dstCol % patCols,
// dstRow % patRows). sample: the mosaic of the generator's pixel type, read
// only inside [0, width) x [0, height). Out-of-image taps repeat with the
// pattern period. Slots at index >= count hold the packing of dx = dy =
// weight16 = 0 (and weight bits 0), as the host table does.
inline Halide::Expr build_cfa_table_demosaic_expr(Halide::Expr x, Halide::Expr y, Halide::Expr c,
                                                  Halide::Func sample, Halide::Func taps, Halide::Func counts,
                                                  const std::vector<Halide::Expr>& table_scalars,
                                                  const ceyx_cfa_table::CfaTableShape& shape,
                                                  Halide::Expr width, Halide::Expr height, int slots,
                                                  Halide::Type pixel_type) {
    using Halide::Expr;
    using namespace ceyx_cfa_table;
    const Expr& phase = shape.phase;

    auto map = [&](Expr coord, Expr size, Expr period) {
        Expr fast = Halide::select(coord < 0, coord + period, coord >= size, coord - period, coord);
        return Halide::select(shape.edge_fast, fast, map_repeat_coord_period(coord, size, period));
    };
    // The packed word of `tap` for this pixel's phase and plane c.
    auto tap_word = [&](int tap) -> Expr {
        if (table_scalars.empty()) {
            return taps(kTapWordPacked, tap, c, phase);
        }
        // Period 2: the phase is one of 4 and c is unrolled, so this folds to
        // a select over kernel scalars (no table load).
        const int phases = static_cast<int>(table_scalars.size()) / (kScalarPlanes * slots);
        Expr word = table_scalars[0];
        for (int scalar_phase = phases - 1; scalar_phase >= 0; --scalar_phase) {
            for (int plane = kScalarPlanes - 1; plane >= 0; --plane) {
                word = Halide::select(phase == scalar_phase && c == plane,
                                      table_scalars[(scalar_phase * kScalarPlanes + plane) * slots + tap], word);
            }
        }
        return word;
    };
    auto offset = [&](Expr word, int shift) {
        return Halide::unsafe_promise_clamped(((word >> shift) & kOffsetFieldMask) - kOffsetBias,
                                              -shape.offset_limit, shape.offset_limit);
    };
    auto tap_sample = [&](Expr word) {
        return sample(map(x + offset(word, 0), width, shape.columns),
                      map(y + offset(word, kVerticalOffsetShift), height, shape.rows));
    };

    if (pixel_type == Halide::UInt(16)) {
        // Every slot: a slot at index >= count has weight 0 and adds 0.
        Expr total = ceyx_f32::u32(kUint16RoundingOffset);
        for (int tap = 0; tap < slots; ++tap) {
            Expr word = tap_word(tap);
            Expr weight16 = (word >> kWeight16Shift) & kWeight16Mask;
            total += Halide::cast<uint32_t>(tap_sample(word)) * Halide::cast<uint32_t>(weight16);
        }
        return Halide::cast<uint16_t>(total >> ceyx_f32::u32(kUint16WeightShift));
    }
    if (pixel_type != Halide::Float(32)) {
        std::ostringstream message;
        message << "build_cfa_table_demosaic_expr: pixel type must be uint16 or float32, got " << pixel_type;
        throw Halide::CompileError(message.str());
    }
    // Only the first `count` taps: a zero-weight tap inside count still adds
    // pixel * 0 (NaN and infinity propagate as in the SDK). NaN operand choice
    // of the SDK reference CPU (f32_propagate_nan), as build_demosaic_expr_float32.
    Expr count = table_scalars.empty() ? counts(c, phase) : Expr();
    ceyx_f64::Builder builder;
    Expr total = ceyx_f32::u32(0);
    for (int tap = 0; tap < slots; ++tap) {
        Expr word = tap_word(tap);
        Expr active = table_scalars.empty() ? Expr(tap) < count : ((word >> kScalarActiveShift) & 1) == 1;
        Expr weight = builder.ops.bind(Halide::cast<uint32_t>(taps(kTapWordWeightBits, tap, c, phase)));
        Expr pixel = builder.ops.bind(Halide::reinterpret(Halide::UInt(32), tap_sample(word)));
        Expr product = builder.ops.bind(
            ceyx_f32::f32_propagate_nan(pixel, weight, ceyx_f32::f32_mul(pixel, weight)));
        Expr sum = ceyx_f32::f32_propagate_nan(total, product, ceyx_f32::f32_add(total, product));
        total = builder.ops.bind(Halide::select(active, sum, total));
    }
    return Halide::reinterpret(Halide::Float(32), builder.wrap(total));
}

#endif  // CEYX_DNG_CFA_TABLE_DEMOSAIC_EXPR_H
