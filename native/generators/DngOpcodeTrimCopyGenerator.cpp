// GPU opcode family kernel: TrimBounds (OL3_GPU_DESIGN.md 3.11).
// The SDK's Trim moves no pixel; the chain's image is a device buffer starting
// at its bounds' top-left, so a trim is a copy of the trim rectangle into a new
// origin-0 buffer: dst(x, y, c) = src(x + dx, y + dy, c). No arithmetic, so
// every pixel type (pixel=uint16|float32|uint32) is the same copy.
// planes = 3: x, y, c interleaved; planes = 1: 2-D x, y (dng_opcode_planes.h).
#include "Halide.h"
#include "dng_halide_utils.h"
#include "dng_opcode_planes.h"

using namespace Halide;

class DngOpcodeTrimCopyGenerator : public Generator<DngOpcodeTrimCopyGenerator> {
public:
    GeneratorParam<int> planes{"planes", 3};
    GeneratorParam<Type> pixel{"pixel", UInt(16)};  // uint16 | float32 | uint32 (dng_opcode_planes.h)
    Input<Buffer<>> src{"src"};
    Input<int32_t> dx{"dx"};                // trim.l - bounds.l
    Input<int32_t> dy{"dy"};                // trim.t - bounds.t
    Output<Buffer<>> dst{"dst"};

    void configure() { ceyx_planes::set_layout(planes, pixel, src, dst); }

    void generate() {
        Var x("x"), y("y"), c("c");
        // Only the layout strides are pinned: the source rectangle is larger
        // than the destination, so the source plane bounds stay unconstrained
        // exactly as before.
        ceyx_planes::constrain_strides(src, planes);
        ceyx_planes::constrain_layout(dst, planes);
        ceyx_planes::define_pixel(dst, planes, x, y, c,
                                  ceyx_planes::pixel_at(src, planes, x, y, c, dx, dy));
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            // The default ShiftInwards cannot shift a tile into an output
            // narrower than 16 px: it would write before the allocation.
            if (planes == ceyx_planes::kRgbPlanes) dst.reorder(c, x, y).unroll(c);
            // Without never_partition_all the GuardWithIf split is partitioned into an
            // interior and two edge copies of the thread loops, each with the whole
            // body (as DngLinearizeGenerator.cpp).
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16,
                         TailStrategy::GuardWithIf)
               .never_partition_all();
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeTrimCopyGenerator, dng_opcode_trim_copy)
