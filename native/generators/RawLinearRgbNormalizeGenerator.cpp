// Normalize-only pre-pass for the generic RAW linear-RGB route (Foveon X3F).
//
// Why a kernel at all: the plain Stage4 entry takes exactly one linear term,
// `float src_scale` (include/dng_render_params.h:85,95). Black subtraction is an
// OFFSET, and an offset cannot be folded into that multiplier, so on the
// TWO-STAGE route the normalize happens here, once, before the handoff. The
// unscaled route no longer takes this kernel: RawLinearRgbFusedRenderGenerator
// carries its own black/inv_range inputs and folds this exact arithmetic into
// the render's sample callback. This kernel remains the scaled-decode route,
// the DNG_RAW_FUSED_LINEAR_RGB_RENDER=0 control arm and the CPU-oracle input.
//
// This is a pre-pass and nothing else: no demosaic, no interpolation, no
// neighbourhood access. Every output element reads exactly the co-located input
// element, so there is no boundary rule and the kernel is trivially total (this
// also means it can never over-read the X3F color3 buffer, which -- unlike
// LibRaw's mosaic buffer -- carries no (height+8) slack rows).
//
// The arithmetic and the rounding constants are identical to the normalize
// expression already fused into RawBayerDemosaicGenerator and
// RawXTransDemosaicGenerator; the CPU reference in
// src/pipeline/raw_demosaic_reference.cpp is a literal transcription of it, so the
// >=99 dB / max_abs<=1 gate measures codegen, not algorithm choice.
//
// The output is a plain 3-D buffer indexed by channel, never a multi-value
// (tupled) Func: Halide v21's SPIR-V R==G defect makes that a Vulkan dead end.
// There is likewise no root-materialising schedule directive. The acceptance
// gate greps this file for both names and requires zero occurrences, so neither
// is spelled out even in prose here.
#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

class RawLinearRgbNormalize : public Halide::Generator<RawLinearRgbNormalize> {
public:
    Input<Buffer<uint16_t>> src{"src", 3};    // x, y, c interleaved
    // Per-COMPONENT black, indexed by component number (not by colour key).
    // Runtime data, not a compile-time parameter: it is per-file metadata,
    // exactly like the black tile on the mosaic kernels.
    Input<Buffer<float>> black{"black", 1};   // 3 entries
    Input<float> inv_range{"inv_range"};      // 65535 / (white - max_component_black)
    Output<Buffer<uint16_t>> dst{"dst", 3};   // x, y, RGB interleaved

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(3);
        src.dim(2).set_bounds(0, 3);
        src.dim(2).set_stride(1);
        black.dim(0).set_bounds(0, 3);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);

        Expr level = black(c);
        Expr v = (cast<float>(src(x, y, c)) - level) * inv_range;
        Expr value = clamp(v, 0.0f, 65535.0f);
        dst(x, y, c) = cast<uint16_t>(clamp(floor(value + 0.5f), 0.0f, 65535.0f));
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");

        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf)
               .unroll(c)
               .never_partition_all();
        } else {
            Var yo("yo"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .split(y, yo, yi, 32)
               .parallel(yo)
               .vectorize(x, 8)
               .unroll(c);
        }
    }
};

HALIDE_REGISTER_GENERATOR(RawLinearRgbNormalize, raw_linear_rgb_normalize)
