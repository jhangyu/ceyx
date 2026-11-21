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
#include "dng_opcode_planes.h"

using namespace Halide;

class DngOpcodeLut16Generator : public Generator<DngOpcodeLut16Generator> {
public:
    GeneratorParam<int> planes{"planes", 3};  // 3: x, y, c interleaved; 1: 2-D x, y
    Input<Buffer<uint16_t>> src{"src"};
    Input<Buffer<uint16_t, 1>> lut{"lut"};   // 65536 entries
    Input<int32_t> top{"top"};
    Input<int32_t> left{"left"};
    Input<int32_t> bottom{"bottom"};
    Input<int32_t> right{"right"};
    Input<int32_t> plane_begin{"plane_begin"};
    Input<int32_t> plane_end{"plane_end"};
    Input<int32_t> row_pitch{"row_pitch"};
    Input<int32_t> col_pitch{"col_pitch"};
    Output<Buffer<uint16_t>> dst{"dst"};

    void configure() { ceyx_planes::set_dimensions(planes, src, dst); }

    void generate() {
        Var x("x"), y("y"), c("c");
        ceyx_planes::constrain_layout(src, planes);
        ceyx_planes::constrain_layout(dst, planes);
        lut.dim(0).set_bounds(0, 65536);

        ceyx_area::AreaSpecInputs area{top,         left,      bottom,    right,
                                       plane_begin, plane_end, row_pitch, col_pitch};
        Expr in = ceyx_planes::pixel_at(src, planes, x, y, c);
        ceyx_planes::define_pixel(
            dst, planes, x, y, c,
            select(ceyx_area::area_target(area, x, y, ceyx_planes::plane_coordinate(planes, c)),
                   lut(cast<int32_t>(in)), in));
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        const bool rgb = planes == ceyx_planes::kRgbPlanes;
        if (get_target().has_gpu_feature()) {
            if (rgb) dst.bound(c, 0, ceyx_planes::kRgbPlanes).reorder(c, x, y);
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
            if (rgb) dst.unroll(c);
        } else {
            Var yo2("yo2"), yi2("yi2");
            if (rgb) dst.bound(c, 0, ceyx_planes::kRgbPlanes).reorder(c, x, y);
            dst.split(y, yo2, yi2, 64, TailStrategy::GuardWithIf)
               .parallel(yo2)
               .vectorize(x, 16, TailStrategy::GuardWithIf);
            if (rgb) dst.unroll(c);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeLut16Generator, dng_opcode_lut16)
