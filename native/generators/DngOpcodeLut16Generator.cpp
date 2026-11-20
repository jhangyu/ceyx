// GPU opcode family kernel: MapTable, MapPolynomial (OL3_GPU_DESIGN.md 3.4, 3.5).
// Both opcodes are a pure function of (plane, 16-bit value): the host builds
// the 65536-entry table with the SDK's own code (MapTable: the opcode's table;
// MapPolynomial: the SDK opcode applied to a ramp image), so the kernel is an
// exact gather on the pixels the opcode's area spec selects and copies every
// other pixel. src and dst are the same buffer (in place), so every loop split
// uses GuardWithIf: the default ShiftInwards would apply the table twice to
// the pixels of the overlapping tail tile.
#include "Halide.h"
#include "dng_halide_utils.h"
#include "dng_area_spec_expr.h"

using namespace Halide;

namespace {
constexpr int kPlanes = 3;
}  // namespace

class DngOpcodeLut16Generator : public Generator<DngOpcodeLut16Generator> {
public:
    Input<Buffer<uint16_t, 3>> src{"src"};   // x, y, c interleaved
    Input<Buffer<uint16_t, 1>> lut{"lut"};   // 65536 entries
    Input<int32_t> top{"top"};
    Input<int32_t> left{"left"};
    Input<int32_t> bottom{"bottom"};
    Input<int32_t> right{"right"};
    Input<int32_t> plane_begin{"plane_begin"};
    Input<int32_t> plane_end{"plane_end"};
    Input<int32_t> row_pitch{"row_pitch"};
    Input<int32_t> col_pitch{"col_pitch"};
    Output<Buffer<uint16_t, 3>> dst{"dst"};

    void generate() {
        Var x("x"), y("y"), c("c");
        src.dim(0).set_stride(kPlanes);
        src.dim(2).set_bounds(0, kPlanes);
        src.dim(2).set_stride(1);
        dst.dim(0).set_stride(kPlanes);
        dst.dim(2).set_bounds(0, kPlanes);
        dst.dim(2).set_stride(1);
        lut.dim(0).set_bounds(0, 65536);

        ceyx_area::AreaSpecInputs area{top,         left,      bottom,    right,
                                       plane_begin, plane_end, row_pitch, col_pitch};
        Expr in = src(x, y, c);
        dst(x, y, c) = select(ceyx_area::area_target(area, x, y, c), lut(cast<int32_t>(in)), in);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            dst.bound(c, 0, kPlanes)
               .reorder(c, x, y)
               .gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf)
               .unroll(c);
        } else {
            Var yo2("yo2"), yi2("yi2");
            dst.bound(c, 0, kPlanes)
               .reorder(c, x, y)
               .split(y, yo2, yi2, 64, TailStrategy::GuardWithIf)
               .parallel(yo2)
               .vectorize(x, 16, TailStrategy::GuardWithIf)
               .unroll(c);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeLut16Generator, dng_opcode_lut16)
