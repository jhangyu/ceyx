// Fused normalize + X-Trans 6x6 demosaic for the generic RAW route.
//
// This kernel ships a bounded, preview-grade interpolation, NOT a port of the
// LibRaw/dcraw Markesteijn framework. The formula:
//   own channel   -> the normalized sample itself
//   other channel -> weighted mean of the 5x5 neighbours of that colour,
//                    w(i,j) = 1 / (1 + i*i + j*j)
// The 5x5 window guarantees at least one site of every colour for all 36
// phases (shift positions) of the canonical Fujifilm tile, which is what
// makes the algorithm total; the test asserts that property directly rather
// than trusting it.
//
// The CPU reference in src/pipeline/raw_demosaic_reference.cpp is a literal
// transcription of the same formula, so the >=99 dB / max_abs<=1 gate
// measures codegen, not algorithm choice.
//
// Normalize is an EXPRESSION consumed by the demosaic - never a materialised
// intermediate (spec section 7, stage R1). The schedule below therefore
// contains no root-materialising directive; the acceptance gate greps this
// file for that directive and requires zero occurrences, so the name is
// deliberately not spelled out even in prose here.
//
// The output is a plain 3-D buffer indexed by channel, never a multi-value
// (tupled) Func: Halide v21's SPIR-V R==G defect makes that a Vulkan dead end
// (see the Stage4 split-kernel notes). The acceptance gate greps this file for
// that type's name and requires zero occurrences, so - as with the
// root-materialising directive above - the name is deliberately not spelled
// out even in prose here.
#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

class RawXTransDemosaic : public Halide::Generator<RawXTransDemosaic> {
public:
    Input<Buffer<uint16_t>> src{"src", 2};   // x, y mosaic
    // Runtime, not a compile-time parameter: the 6x6 arrangement is per-file
    // data (validated against the canonical tile's phase family by
    // src/pipeline/raw_contract_validate.cpp), exactly like red_x/red_y on the Bayer
    // kernel. One AOT kernel serves every camera.
    Input<Buffer<int32_t>> cfa{"cfa", 2};    // 6x6 RawColorKey values
    Input<Buffer<float>> black{"black", 2};  // black repeat tile
    Input<float> inv_range{"inv_range"};     // 65535 / (white - black_max)
    // Full mosaic extent: the host may pass a row/column crop of the mosaic
    // (segmented dispatch), so the CFA edge wrap must not use the crop extent.
    Input<int32_t> mosaic_width{"mosaic_width"};
    Input<int32_t> mosaic_height{"mosaic_height"};
    Output<Buffer<uint16_t>> dst{"dst", 3};  // x, y, RGB interleaved

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(1);
        cfa.dim(0).set_bounds(0, 6);
        cfa.dim(1).set_bounds(0, 6);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);

        Expr width = mosaic_width;
        Expr height = mosaic_height;
        Expr bw = max(black.dim(0).extent(), 1);
        Expr bh = max(black.dim(1).extent(), 1);

        // R1 fused into R2: one expression, no intermediate frame. The body
        // lives in dng_halide_utils.h (build_xtrans_demosaic_expr) so the fused
        // X-Trans demosaic+render kernel runs the identical arithmetic.
        dst(x, y, c) = build_xtrans_demosaic_expr(
            x, y, c,
            [&](Expr sx, Expr sy) { return src(sx, sy); },
            [&](Expr i, Expr j) { return cfa(i, j); },
            [&](Expr i, Expr j) { return black(i, j); },
            width, height, bw, bh, inv_range);
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");

        // GPU: one 3-lane vector store per pixel, so the 5x5 window is read
        // once for all three channels. unroll(c) emitted one store per
        // channel, each carrying its own copy of the window (Halide CSE is
        // per stored expression; see schedule_rgba8_output in
        // dng_halide_utils.h for the same defect on the RGBA8 kernels).
        // No loop partitioning: the partitioned edge and interior copies of the
        // window raised register pressure, and on Mali the spills set the
        // per-thread stack (80 B vs 48 B, Halide 22, Immortalis-G925 offline
        // compiler), which sizes the device-wide stack pool kept until device
        // release.
        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf)
               .vectorize(c)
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

HALIDE_REGISTER_GENERATOR(RawXTransDemosaic, raw_xtrans_demosaic)
