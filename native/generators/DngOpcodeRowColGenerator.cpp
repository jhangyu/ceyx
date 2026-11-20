// GPU opcode family kernel: DeltaPerRow, DeltaPerColumn, ScalePerRow, ScalePerColumn
// (OL3_GPU_DESIGN.md 3.6-3.9), byte-identical to the DNG SDK CPU Apply.
//
// SDK per target pixel (dng_misc_opcodes.cpp): x = float(u16), then
//   Delta*: y = Pin_real32(0, x + delta, 1)    (delta = table[k] * fScale, host-computed)
//   Scale*: y = Min_real32(x * scale, 1)
// and the float is stored back as uint16 (f32_to_u16_sdk_store). Every other
// float operation is the integer-emulated IEEE operation of sdk_f32_exact.h,
// so Metal and Vulkan give the same bits. Pixels the opcode does not target keep their value (the SDK's
// uint16 -> float -> uint16 round trip is the identity for all 65536 values).
//
// `table` is indexed by buffer coordinate (row y or column x), host-expanded
// from the SDK table: entry = delta/scale bits of the row/column, 0 elsewhere.
// It is as long as max(width, height).
#include "Halide.h"
#include "dng_area_spec_expr.h"
#include "sdk_f32_exact.h"

using namespace Halide;

namespace {

constexpr int kPlanes = 3;
constexpr int kConversionTableSize = 65536;

}  // namespace

class DngOpcodeRowColGenerator : public Generator<DngOpcodeRowColGenerator> {
public:
    Input<Buffer<uint16_t, 3>> src{"src"};  // x, y, c interleaved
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
    Output<Buffer<uint16_t, 3>> dst{"dst"};

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(kPlanes);
        src.dim(2).set_bounds(0, kPlanes);
        src.dim(2).set_stride(1);
        dst.dim(0).set_stride(kPlanes);
        dst.dim(2).set_bounds(0, kPlanes);
        dst.dim(2).set_stride(1);
        u16_to_f32.dim(0).set_bounds(0, kConversionTableSize);

        ceyx_area::AreaSpecInputs area{top, left, bottom, right, plane_begin, plane_end,
                                       row_pitch, col_pitch, Expr(0), Expr(0)};

        // No select on is_scale / by_column: a comparison of a scalar input is a
        // bool kernel argument, which Vulkan on Mali misreads (area_plane_flag).
        Expr operand = table(y + (x - y) * by_column);
        Expr value = u16_to_f32(cast<int32_t>(src(x, y, c)));
        Expr delta_result = ceyx_f32::f32_pin_sdk(ceyx_f32::u32(0), ceyx_f32::f32_add(value, operand),
                                                  ceyx_f32::u32(ceyx_f32::kOne));
        Expr scale_result = ceyx_f32::f32_min_sdk(ceyx_f32::f32_mul(value, operand),
                                                  ceyx_f32::u32(ceyx_f32::kOne));
        Expr result = delta_result ^ ((delta_result ^ scale_result) & (ceyx_f32::u32(0) - cast<uint32_t>(is_scale)));
        Expr stored = ceyx_f32::f32_to_u16_sdk_store(result);
        dst(x, y, c) = ceyx_area::area_blend(area, x, y, c, stored, src(x, y, c));
    }

    void schedule() {
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            dst.bound(c, 0, kPlanes)
               .reorder(c, x, y)
               // GuardWithIf: the default shift-inwards tail would compute edge
               // pixels twice, and a second pass over the in-place buffer would
               // apply the opcode twice.
               .gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf)
               .unroll(c);
        } else {
            dst.bound(c, 0, kPlanes).reorder(c, x, y).parallel(y);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeRowColGenerator, dng_opcode_rowcol)
