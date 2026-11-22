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

#include <sstream>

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
// Fields of one packed tap.
constexpr int kFieldHorizontalOffset = 0;
constexpr int kFieldVerticalOffset = 1;
constexpr int kFieldWeight16 = 2;
// weight16 / 256 is the SDK's real32 weight (dng_bilinear_kernel::Finalize):
// the float of weight16 with the exponent lowered by 8.
constexpr uint32_t kWeight16ExponentShift = 8u << 23;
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

}  // namespace ceyx_cfa_table

// taps: int32 Func (field, tap, plane, phase); counts: int32 Func (plane, phase);
// phase = phase_row * pattern_columns + phase_column, phase_row = y mod
// pattern_rows and phase_column = x mod pattern_columns in Stage 2 image
// coordinates (dng_mosaic_info.cpp Interpolate: dstCol % patCols, dstRow % patRows).
// sample: the mosaic of the generator's pixel type, read only inside
// [0, width) x [0, height). Out-of-image taps repeat with the pattern period.
inline Halide::Expr build_cfa_table_demosaic_expr(Halide::Expr x, Halide::Expr y, Halide::Expr c,
                                                  Halide::Func sample, Halide::Func taps, Halide::Func counts,
                                                  Halide::Expr pattern_columns, Halide::Expr pattern_rows,
                                                  Halide::Expr width, Halide::Expr height,
                                                  Halide::Type pixel_type) {
    using Halide::Expr;
    using namespace ceyx_cfa_table;
    // The pattern sizes are 1..8 by the table's contract; the promise lets
    // bounds inference size the table reads and emits no code.
    Expr columns = Halide::unsafe_promise_clamped(pattern_columns, 1, kMaximumPatternSize);
    Expr rows = Halide::unsafe_promise_clamped(pattern_rows, 1, kMaximumPatternSize);
    // x, y >= 0 and the divisor is a runtime value: a 32-bit division on every
    // backend (a constant divisor would lower through a 64-bit multiply on Vulkan).
    Expr phase = (y % rows) * columns + x % columns;

    auto tap_field = [&](int tap, int field) { return taps(field, tap, c, phase); };
    auto tap_sample = [&](int tap) {
        Expr horizontal = Halide::unsafe_promise_clamped(tap_field(tap, kFieldHorizontalOffset),
                                                         -kMaximumPatternSize, kMaximumPatternSize);
        Expr vertical = Halide::unsafe_promise_clamped(tap_field(tap, kFieldVerticalOffset),
                                                       -kMaximumPatternSize, kMaximumPatternSize);
        return sample(map_repeat_coord_period(x + horizontal, width, columns),
                      map_repeat_coord_period(y + vertical, height, rows));
    };

    if (pixel_type == Halide::UInt(16)) {
        // Every slot: a slot at index >= count has weight 0 and adds 0.
        Expr total = ceyx_f32::u32(kUint16RoundingOffset);
        for (int tap = 0; tap < kMaximumTaps; ++tap) {
            total += Halide::cast<uint32_t>(tap_sample(tap)) * Halide::cast<uint32_t>(tap_field(tap, kFieldWeight16));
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
    Expr count = counts(c, phase);
    ceyx_f64::Builder builder;
    Expr total = ceyx_f32::u32(0);
    for (int tap = 0; tap < kMaximumTaps; ++tap) {
        Expr weight16 = Halide::cast<uint32_t>(tap_field(tap, kFieldWeight16));
        Expr weight = builder.ops.bind(Halide::select(weight16 == ceyx_f32::u32(0), ceyx_f32::u32(0),
                                                      ceyx_f32::f32_from_small_uint(weight16) -
                                                          ceyx_f32::u32(kWeight16ExponentShift)));
        Expr pixel = builder.ops.bind(Halide::reinterpret(Halide::UInt(32), tap_sample(tap)));
        Expr product = builder.ops.bind(
            ceyx_f32::f32_propagate_nan(pixel, weight, ceyx_f32::f32_mul(pixel, weight)));
        Expr sum = ceyx_f32::f32_propagate_nan(total, product, ceyx_f32::f32_add(total, product));
        total = builder.ops.bind(Halide::select(tap < count, sum, total));
    }
    return Halide::reinterpret(Halide::Float(32), builder.wrap(total));
}

#endif  // CEYX_DNG_CFA_TABLE_DEMOSAIC_EXPR_H
