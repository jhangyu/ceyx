// GPU opcode family kernel: MapTable, MapPolynomial (OL3_GPU_DESIGN.md 3.4, 3.5).
// Minimal body placed by the foundation step so the build declares every
// family kernel; the family's owner replaces it with the SDK-identical kernel
// (generators/sdk_f32_exact.h, generators/dng_area_spec_expr.h). Not called
// by the host until then.
#include "Halide.h"

using namespace Halide;

class DngOpcodeLut16Generator : public Generator<DngOpcodeLut16Generator> {
public:
    Input<Buffer<uint16_t, 3>> src{"src"};  // x, y, c interleaved
    Output<Buffer<uint16_t, 3>> dst{"dst"};

    void generate() {
        Var x("x"), y("y"), c("c");
        dst(x, y, c) = src(x, y, c);
    }

    void schedule() {
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeLut16Generator, dng_opcode_lut16)
