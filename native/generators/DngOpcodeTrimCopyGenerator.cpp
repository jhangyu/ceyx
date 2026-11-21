// GPU opcode family kernel: TrimBounds (OL3_GPU_DESIGN.md 3.11).
// The SDK's Trim moves no pixel; the chain's image is a device buffer starting
// at its bounds' top-left, so a trim is a copy of the trim rectangle into a new
// origin-0 buffer: dst(x, y, c) = src(x + dx, y + dy, c). No arithmetic.
#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

class DngOpcodeTrimCopyGenerator : public Generator<DngOpcodeTrimCopyGenerator> {
public:
    Input<Buffer<uint16_t, 3>> src{"src"};  // x, y, c interleaved
    Input<int32_t> dx{"dx"};                // trim.l - bounds.l
    Input<int32_t> dy{"dy"};                // trim.t - bounds.t
    Output<Buffer<uint16_t, 3>> dst{"dst"};

    void generate() {
        Var x("x"), y("y"), c("c");
        src.dim(0).set_stride(3);
        src.dim(2).set_stride(1);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);
        dst(x, y, c) = src(x + dx, y + dy, c);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            dst.reorder(c, x, y).unroll(c).gpu_tile(x, y, xo, yo, xi, yi, 16, 16);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeTrimCopyGenerator, dng_opcode_trim_copy)
