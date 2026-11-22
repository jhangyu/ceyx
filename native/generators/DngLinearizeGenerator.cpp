// Stage 1 -> Stage 2 on the GPU: linearization table, black level (repeat
// pattern and row/column deltas), white level, clamp and active-area crop in
// one pass (docs/logs/2026-11-21/phase21-lin/kernel-design.md sections 2-5).
//
// The SDK (dng_linearization_info.cpp, dng_linearize_plane) does all of its
// real64 work while it BUILDS the per-plane tables; the host gets those tables
// from the SDK's own code, so this kernel only repeats the SDK's per-pixel
// step (Process):
//   uint16 input (byte/short Stage 1): table read and int32 math, no float;
//     dst = Pin_uint16((T[src] - (B1[row] - 128) - B2[row][col]) >> 8).
//     The SDK's single-LUT case and the Ceyx constant-black collapse are the
//     same formula with T = T16 << 8 and zero black tables, because
//     (T16 * 256 + 128) >> 8 == T16.
//   uint32 input (long Stage 1): Pin_real32(0, ((real32) src) * fScale - b1 - b2, 1),
//     the same integer-emulated float32 operations (float_linear below).
//   float32 input: src * fScale - b1 - b2, no clamp, in the integer-emulated
//     float32 operations of sdk_f32_exact.h (float_linear below).
//   The host zero-fills absent black tables with +0.0f; y - (+0.0f) == y in
//   IEEE round-to-nearest-even for every y, so one formula covers the SDK's
//   scale-only branch. For uint32 input only the uint32-to-float32 conversion
//   is native (strict_float target; on Vulkan the runtime fork adds
//   NoContraction); every real32 operation after it is the shared emulated one.
// Black phase: x, y are active-area coordinates, as the SDK's dstRow/dstCol.
// Crop: the kernel reads the whole source (origin 0) at (source_left,
// source_top) = active-area top-left minus source bounds top-left and writes
// a new active-area-sized buffer with origin 0.
#include "Halide.h"
#include "dng_halide_utils.h"
#include "sdk_f32_exact.h"

#include <sstream>
#include <stdexcept>
#include <vector>

using namespace Halide;

namespace {
constexpr int kInterleavedPlanes = 3;
constexpr int kScaleTableEntries = 65536;
// The SDK subtracts 128 from the 1D black entry so that the >> 8 rounds to
// nearest (dng_linearization_info.cpp, integer Process path).
constexpr int kFixedPointRoundingBias = 128;
constexpr int kFixedPointFractionBits = 8;
constexpr int kUint16Max = 65535;

enum class LinearizeLayout { Mosaic, Interleaved };
}  // namespace

class DngLinearizeGenerator : public Generator<DngLinearizeGenerator> {
public:
    GeneratorParam<Type> input_type{"input_type", UInt(16)};  // uint16 | uint32 | float32
    GeneratorParam<LinearizeLayout> layout{"layout", LinearizeLayout::Mosaic,
                                           {{"mosaic", LinearizeLayout::Mosaic},
                                            {"interleaved", LinearizeLayout::Interleaved}}};

    // Mosaic: (x, y). Interleaved: (x, y, c), stride 3. Types set in configure().
    Input<Buffer<>> src{"src"};
    Input<int32_t> source_left{"source_left"};
    Input<int32_t> source_top{"source_top"};
    // [rows] (+ plane); extent >= 1, zeros when the SDK has no 1D table.
    // int32 for uint16 input, real32 otherwise.
    Input<Buffer<>> black_rows{"black_rows"};
    // [pattern_rows * pattern_cols] (+ plane), zeros when the SDK has no 2D table.
    Input<Buffer<>> black_pattern{"black_pattern"};
    Input<int32_t> black_pattern_rows{"black_pattern_rows"};
    Input<int32_t> black_pattern_cols{"black_pattern_cols"};
    // uint16 for uint16 input, float32 otherwise; active-area sized, origin 0.
    Output<Buffer<>> dst{"dst"};

    void configure() {
        const Type type = input_type;
        if (!(type == UInt(16) || type == UInt(32) || type == Float(32))) {
            std::ostringstream message;
            message << "DngLinearizeGenerator: input_type expected uint16, uint32 or float32, got " << type;
            throw std::invalid_argument(message.str());
        }
        const int plane_dimensions = interleaved() ? 1 : 0;
        const Type table_type = integer_path() ? Int(32) : Float(32);
        src.set_type(type);
        src.set_dimensions(2 + plane_dimensions);
        black_rows.set_type(table_type);
        black_rows.set_dimensions(1 + plane_dimensions);
        black_pattern.set_type(table_type);
        black_pattern.set_dimensions(1 + plane_dimensions);
        dst.set_type(integer_path() ? UInt(16) : Float(32));
        dst.set_dimensions(2 + plane_dimensions);
        if (integer_path()) {
            // [65536] (+ plane): the SDK's int32 scale table (or the folded uint16 LUT << 8).
            scale_table = add_input<Buffer<>>("scale_table", Int(32), 1 + plane_dimensions);
        } else if (interleaved()) {
            scale_per_plane = add_input<Buffer<>>("scale", Float(32), 1);  // fScale per plane
        } else {
            scale_scalar = add_input<float>("scale");  // fScale
        }
    }

    void generate() {
        if (interleaved()) {
            src.dim(0).set_stride(kInterleavedPlanes);
            src.dim(2).set_bounds(0, kInterleavedPlanes);
            src.dim(2).set_stride(1);
            dst.dim(0).set_stride(kInterleavedPlanes);
            dst.dim(2).set_bounds(0, kInterleavedPlanes);
            dst.dim(2).set_stride(1);
            black_rows.dim(1).set_bounds(0, kInterleavedPlanes);
            black_pattern.dim(1).set_bounds(0, kInterleavedPlanes);
        }

        const Expr rows = black_rows.dim(0).extent();
        const Expr source = src(at({x + source_left, y + source_top}));
        const Expr b1 = black_rows(at({y % rows}));
        const Expr b2 = black_pattern(at({(y % black_pattern_rows) * black_pattern_cols + x % black_pattern_cols}));

        Expr value;
        if (integer_path()) {
            if (interleaved()) {
                scale_table->dim(1).set_bounds(0, kInterleavedPlanes);
            }
            scale_table->dim(0).set_bounds(0, kScaleTableEntries);
            const Expr table = (*scale_table)(at({cast<int32_t>(source)}));
            const Expr fixed = ((table - (b1 - kFixedPointRoundingBias)) - b2) >> kFixedPointFractionBits;
            value = cast<uint16_t>(clamp(fixed, 0, kUint16Max));
        } else {
            if (interleaved()) {
                scale_per_plane->dim(0).set_bounds(0, kInterleavedPlanes);
            }
            const Expr scale = interleaved() ? Expr((*scale_per_plane)(c)) : Expr(*scale_scalar);
            if (input_type.value() == Float(32)) {
                value = float_linear(source, scale, b1, b2);
            } else {
                // uint32 input. (real32) src: round to nearest even (Metal static_cast; Vulkan RoundingModeRTE),
                // never subnormal, so the native conversion matches the SDK (real32) cast (round to nearest
                // even, values above 2^24 round). The arithmetic is the float32 path's.
                // Pin_real32(0, x, 1) with the SDK's selects (dng_utils.h): a NaN becomes 1 whatever its payload.
                const Expr linear = reinterpret(UInt(32), float_linear(cast<float>(source), scale, b1, b2));
                value = reinterpret(Float(32), ceyx_f32::f32_pin_sdk(ceyx_f32::u32(0), linear, ceyx_f32::u32(ceyx_f32::kOne)));
            }
        }
        dst(at({x, y})) = value;
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
        Func out = dst;
        if (interleaved()) {
            out.bound(c, 0, kInterleavedPlanes).reorder(c, x, y).unroll(c);
        }
        if (get_target().has_gpu_feature()) {
            // Without never_partition_all the GuardWithIf split is partitioned into an
            // interior and two edge copies of the thread loops, each with the whole
            // body; one thread runs one copy, so the copies only cost code size and
            // first-use compile (as d532a272 for the RGBA8 outputs).
            out.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf)
               .never_partition_all();
        } else {
            Var row_block("row_block"), row_in_block("row_in_block");
            out.split(y, row_block, row_in_block, 64, TailStrategy::GuardWithIf)
               .parallel(row_block)
               .vectorize(x, 16, TailStrategy::GuardWithIf);
        }
        // One-entry black tables (no SDK table, or the SDK's constant-black
        // collapse; the host binds them then): every index modulo 1 is 0, so this
        // variant drops the three runtime-divisor modulos per pixel and reads one
        // uniform black entry. Same values by identity. Last, so the variant
        // copies the finished schedule above.
        out.specialize(black_rows.dim(0).extent() == 1 && black_pattern_rows == 1 && black_pattern_cols == 1);
    }

private:
    // float32 and uint32 input: src * fScale - b1 - b2 with the integer-emulated IEEE
    // operations of sdk_f32_exact.h (subnormal results kept: native float math
    // flushes them on Metal). The float output is the image, so each operation
    // keeps a NaN operand's payload as the SDK's CPU does (f32_propagate_nan),
    // in the SDK's operand order: (src, fScale), then (running value, black
    // term). The scale and black tables can hold NaN (a DOUBLE BlackLevel tag).
    static Expr float_linear(Expr source, Expr scale, Expr b1, Expr b2) {
        using namespace ceyx_f32;
        auto multiply = [](Expr a, Expr b) { return f32_propagate_nan(a, b, f32_mul(a, b)); };
        auto subtract = [](Expr a, Expr b) { return f32_propagate_nan(a, b, f32_sub(a, b)); };
        Expr linear = multiply(reinterpret(UInt(32), source), reinterpret(UInt(32), scale));
        linear = subtract(linear, reinterpret(UInt(32), b1));
        linear = subtract(linear, reinterpret(UInt(32), b2));
        return reinterpret(Float(32), linear);
    }

    Var x{"x"}, y{"y"}, c{"c"};
    Input<Buffer<>>* scale_table = nullptr;
    Input<Buffer<>>* scale_per_plane = nullptr;
    Input<float>* scale_scalar = nullptr;

    bool interleaved() const { return layout == LinearizeLayout::Interleaved; }
    bool integer_path() const { return input_type.value() == UInt(16); }

    // Appends the plane coordinate for the interleaved layout.
    std::vector<Expr> at(std::vector<Expr> coordinates) const {
        if (interleaved()) {
            coordinates.push_back(c);
        }
        return coordinates;
    }
};

HALIDE_REGISTER_GENERATOR(DngLinearizeGenerator, dng_linearize)
