// GPU opcode family kernel: DeltaPerRow, DeltaPerColumn, ScalePerRow, ScalePerColumn
// (OL3_GPU_DESIGN.md 3.6-3.9), byte-identical to the DNG SDK CPU Apply.
//
// SDK per target pixel (dng_misc_opcodes.cpp): x = float(u16), then
//   Delta*: y = Pin_real32(0, x + delta, 1)    (delta = table[k] * fScale, host-computed)
//   Scale*: y = Min_real32(x * scale, 1)
// and the float is stored back as uint16 (f32_to_u16_sdk_store). pixel=float32
// (float image): x is the sample itself and y is stored unchanged. Every other
// float operation is the integer-emulated IEEE operation of sdk_f32_exact.h,
// so Metal and Vulkan give the same bits. Pixels the opcode does not target keep their value (the SDK's
// uint16 -> float -> uint16 round trip is the identity for all 65536 values).
//
// `table` is indexed by buffer coordinate (row y or column x), host-expanded
// from the SDK table: entry = delta/scale bits of the row/column, 0 elsewhere.
// It is as long as max(width, height).
#include "Halide.h"
#include "dng_halide_utils.h"
#include "dng_area_spec_expr.h"
#include "dng_opcode_planes.h"
#include "sdk_f32_exact.h"

using namespace Halide;

namespace {

constexpr int kConversionTableSize = 65536;

}  // namespace

class DngOpcodeRowColGenerator : public Generator<DngOpcodeRowColGenerator> {
public:
    GeneratorParam<int> planes{"planes", 3};  // 3: x, y, c interleaved; 1: 2-D x, y
    GeneratorParam<int> pixel_range{"pixel_range", static_cast<int>(kSdkPixelRange16)};
    GeneratorParam<Type> pixel{"pixel", UInt(16)};  // uint16 | float32 (dng_opcode_planes.h)
    Input<Buffer<>> src{"src"};
    Input<Buffer<uint32_t, 1>> table{"table"};
    Input<Buffer<uint32_t, 1>> u16_to_f32{"u16_to_f32"};
    Input<int32_t> top{"top"};
    Input<int32_t> left{"left"};
    Input<int32_t> bottom{"bottom"};
    Input<int32_t> right{"right"};
    Input<int32_t> plane_begin{"plane_begin"};
    Input<int32_t> plane_end{"plane_end"};
    Input<int32_t> row_pitch{"row_pitch"};
    Input<int32_t> col_pitch{"col_pitch"};
    Input<int32_t> is_scale{"is_scale"};      // 1 = Scale*, 0 = Delta*
    Input<int32_t> by_column{"by_column"};    // 1 = table indexed by x, 0 = by y
    Output<Buffer<>> dst{"dst"};

    void configure() { ceyx_planes::set_layout(planes, pixel, src, dst); }

    void generate() {
        Var x("x"), y("y"), c("c");

        ceyx_planes::constrain_layout(src, planes);
        ceyx_planes::constrain_layout(dst, planes);
        u16_to_f32.dim(0).set_bounds(0, kConversionTableSize);

        ceyx_area::AreaSpecInputs area{top, left, bottom, right, plane_begin, plane_end,
                                       row_pitch, col_pitch};

        Expr operand = table(select(by_column != 0, x, y));
        Expr sample = ceyx_planes::pixel_at(src, planes, x, y, c);
        Expr value = ceyx_planes::load_float_bits(pixel, u16_to_f32, sample);
        Expr delta_result = ceyx_f32::f32_pin_sdk(ceyx_f32::u32(0), ceyx_f32::f32_add(value, operand),
                                                  ceyx_f32::u32(ceyx_f32::kOne));
        Expr scale_result = ceyx_f32::f32_min_sdk(ceyx_f32::f32_mul(value, operand),
                                                  ceyx_f32::u32(ceyx_f32::kOne));
        Expr result = select(is_scale != 0, scale_result, delta_result);
        Expr stored = ceyx_planes::store_float_bits(pixel, result,
                                                    ceyx_planes::checked_pixel_range(pixel_range));
        ceyx_planes::define_pixel(
            dst, planes, x, y, c,
            select(ceyx_area::area_target(area, x, y, ceyx_planes::plane_coordinate(planes, c)),
                   stored, sample));
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        const bool rgb = planes == ceyx_planes::kRgbPlanes;
        if (rgb) dst.bound(c, 0, ceyx_planes::kRgbPlanes).reorder(c, x, y);
        if (get_target().has_gpu_feature()) {
            // GuardWithIf: the default shift-inwards tail would compute edge
            // pixels twice, and a second pass over the in-place buffer would
            // apply the opcode twice.
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
            if (rgb) dst.unroll(c);
        } else {
            dst.parallel(y);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeRowColGenerator, dng_opcode_rowcol)
