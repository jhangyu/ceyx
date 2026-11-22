#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

// Bilinear demosaic fused with the one exact WarpRectilinear expression
// (build_exact_warp_expr, shared with RectilinearWarp): the output equals the
// DNG SDK's WarpRectilinear Apply on the demosaiced image. The frame and the
// warp are ExactWarpDemosaicFrame (dng_halide_utils.h), the same builder the
// fused DNG render kernels use.
class DngDemosaicWarp : public Halide::Generator<DngDemosaicWarp> {
public:
    // uint16, or float32 for a float Stage 2 (float frame and the warp's
    // float branch: ExactWarpDemosaicFrame).
    GeneratorParam<Type> pixel{"pixel", UInt(16)};
    Input<Buffer<>> src{"src"};      // x, y Bayer CFA; type and dimensions: configure()
    // Argument words: ceyx_exact_warp in include/dng_warp_halide.h.
    Input<Buffer<uint32_t>> params{"params", 1};
    Input<int32_t> warp_mode{"warp_mode"};
    Input<int32_t> origin_x{"origin_x"};          // SDK bounds.l
    Input<int32_t> origin_y{"origin_y"};          // SDK bounds.t
    Input<Buffer<uint32_t>> row_terms{"row_terms", 2};  // word, buffer row
    Input<Buffer<uint32_t>> col_terms{"col_terms", 2};  // word, buffer column
    Input<Buffer<int32_t>> tile_bounds{"tile_bounds", 3};  // bound(4), tile_x, tile_y
    // CFA phase: parity of the red site's column / row (see
    // dng_halide_utils.h::build_demosaic_expr). Runtime inputs because the
    // AOT kernel is compiled once but CFAPattern varies per DNG file.
    Input<int32_t> red_x{"red_x"};
    Input<int32_t> red_y{"red_y"};
    // Full mosaic extent: the host may pass a row/column crop of the mosaic
    // (segmented dispatch), so the CFA edge wrap must not use the crop extent.
    Input<int32_t> mosaic_width{"mosaic_width"};
    Input<int32_t> mosaic_height{"mosaic_height"};
    // Inclusive bounds of the region of the demosaiced frame the bicubic taps
    // of this output tile read (whole frame for an unsegmented dispatch).
    Input<int32_t> tap_x_min{"tap_x_min"};
    Input<int32_t> tap_x_max{"tap_x_max"};
    Input<int32_t> tap_y_min{"tap_y_min"};
    Input<int32_t> tap_y_max{"tap_y_max"};

    Output<Buffer<>> dst{"dst"};  // the pixel type

    ExactWarpDemosaicFrame frame;

    void configure() {
        configure_stage3_pixel(pixel, src, dst, "dng_demosaic_warp");
    }

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(1);
        tile_bounds.dim(0).set_bounds(0, 4);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);

        frame.define(dst, x, y, c, src, red_x, red_y, mosaic_width, mosaic_height,
                     {tap_x_min, tap_x_max, tap_y_min, tap_y_max},
                     bind_exact_warp_inputs(params, row_terms, col_terms, tile_bounds,
                                            warp_mode, origin_x, origin_y));
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");
        frame.schedule_frame(get_target());
        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            // The channel loop is NOT unrolled (schedule_pixel_terms).
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .gpu_tile(x, y, xo, yo, xi, yi, 8, 8, TailStrategy::GuardWithIf);
            frame.schedule_pixel_terms(get_target(), dst, xi, dst);
        } else {
            Var yo("yo"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .split(y, yo, yi, 32)
               .parallel(yo)
               .vectorize(x, 4);
            frame.schedule_pixel_terms(get_target(), dst, yi, dst);
        }
        ExactWarpDemosaicFrame::schedule_warp_mode_kernels(dst, warp_mode);
    }
};

HALIDE_REGISTER_GENERATOR(DngDemosaicWarp, dng_demosaic_warp)
