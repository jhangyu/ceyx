// GPU opcode kernel: FixBadPixelsConstant (SDK dng_bad_pixels.cpp,
// dng_opcode_FixBadPixelsConstant::Apply). Single-plane 16-bit image, any
// opcode list. A pixel equal to `bad` is replaced by the average of its four
// neighbours that are not equal to `bad` (green: the diagonals; red/blue: the
// same-colour pixels two away); with none it stays. The SDK reads every
// neighbour from the unmodified image, so the kernel writes a new buffer.
// Outside the image the SDK repeats the edge 2x2 phase (Get edge_repeat 2, 2),
// which is map_repeat_coord (computed without division, see near_repeat).
// Integer only.
#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

class DngOpcodeBadPixelsConstantGenerator
    : public Generator<DngOpcodeBadPixelsConstantGenerator> {
public:
    Input<Buffer<uint16_t, 2>> src{"src"};  // x, y; absolute coordinates (segment crops)
    // (uint16) fConstant, carried in 32 bits: a 16-bit scalar becomes a 16-bit
    // member of the Vulkan argument uniform block, and the Adreno driver reads
    // it as a different, run-to-run varying value.
    Input<uint32_t> bad{"bad"};
    // A pixel is green when ((x + y + green_parity) & 1) == 0: the SDK's IsGreen
    // on SDK coordinates, (bounds.t + bounds.l + phase + (phase >> 1)) & 1.
    Input<int32_t> green_parity{"green_parity"};
    // Full image extent: the edge repeat must not use a segment crop's extent.
    Input<int32_t> image_width{"image_width"};
    Input<int32_t> image_height{"image_height"};
    Output<Buffer<uint16_t, 2>> dst{"dst"};

    void generate() {
        Var x("x"), y("y");
        src.dim(0).set_stride(1);
        dst.dim(0).set_stride(1);

        // Division-free map_repeat_coord, valid because every offset is at most
        // kCfaRepeat outside the image: for c in [-2, size + 1] it returns c + 2
        // below zero and c - 2 past the end (the clamp covers size 1), the same
        // value map_repeat_coord computes with four runtime-divisor modulos.
        auto near_repeat = [](Expr coordinate, Expr size) {
            return clamp(select(coordinate < 0, coordinate + kCfaRepeat,
                                coordinate >= size, coordinate - kCfaRepeat, coordinate),
                         0, size - 1);
        };
        auto sample = [&](Expr sx, Expr sy) {
            return cast<uint32_t>(
                src(near_repeat(sx, image_width), near_repeat(sy, image_height)));
        };
        const Expr green = ((x + y + green_parity) & 1) == 0;
        const Expr n0 = select(green, sample(x - 1, y - 1), sample(x, y - 2));
        const Expr n1 = select(green, sample(x + 1, y - 1), sample(x, y + 2));
        const Expr n2 = select(green, sample(x - 1, y + 1), sample(x - 2, y));
        const Expr n3 = select(green, sample(x + 1, y + 1), sample(x + 2, y));
        auto counted = [&](Expr n) { return select(n != bad, n, cast<uint32_t>(0)); };
        auto valid = [&](Expr n) { return select(n != bad, cast<uint32_t>(1), cast<uint32_t>(0)); };
        const Expr t = counted(n0) + counted(n1) + counted(n2) + counted(n3);
        const Expr k = valid(n0) + valid(n1) + valid(n2) + valid(n3);
        // SDK rounding: count 4 (sum + 2) >> 2, else (sum + count / 2) / count.
        // k == 0 keeps the centre below; Halide defines x / 0 = 0, so no trap.
        const Expr fixed = select(k == 4, (t + 2) >> 2, (t + (k >> 1)) / k);
        const Expr centre = src(x, y);
        dst(x, y) = select(cast<uint32_t>(centre) == bad && k != 0, cast<uint16_t>(fixed), centre);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeBadPixelsConstantGenerator, dng_opcode_bad_pixels_constant)
