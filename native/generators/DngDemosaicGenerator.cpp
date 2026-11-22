#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

class DngDemosaicBilinear : public Halide::Generator<DngDemosaicBilinear> {
public:
    // uint16, or float32 for a float Stage 2 (the SDK demosaics its floats
    // unscaled into a float Stage 3: build_demosaic_expr_float32).
    GeneratorParam<Type> pixel{"pixel", UInt(16)};
    Input<Buffer<>> src{"src"};  // x, y Bayer CFA; type and dimensions: configure()
    // CFA phase: parity of the red site's column / row (see
    // dng_halide_utils.h::build_demosaic_expr). Runtime inputs because the
    // AOT kernel is compiled once but CFAPattern varies per DNG file.
    Input<int32_t> red_x{"red_x"};
    Input<int32_t> red_y{"red_y"};
    // Full mosaic extent: the host may pass a row/column crop of the mosaic
    // (segmented dispatch), so the CFA edge wrap must not use the crop extent.
    Input<int32_t> mosaic_width{"mosaic_width"};
    Input<int32_t> mosaic_height{"mosaic_height"};
    Output<Buffer<>> dst{"dst"}; // x, y, RGB channel; the pixel type

    void configure() {
        configure_stage3_pixel(pixel, src, dst, "dng_demosaic_bilinear");
    }

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(1);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);

        Expr width = mosaic_width;
        Expr height = mosaic_height;

        auto sample = [&](Expr sx, Expr sy) {
            Expr mx = map_repeat_coord(sx, width);
            Expr my = map_repeat_coord(sy, height);
            return src(mx, my);
        };

        dst(x, y, c) = build_demosaic_expr(x, y, c, sample, red_x, red_y);
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");

        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .gpu_tile(x, y, xo, yo, xi, yi, 16, 16)
               .vectorize(c);  // one store for R, G, B: the taps are loaded once per pixel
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

HALIDE_REGISTER_GENERATOR(DngDemosaicBilinear, dng_demosaic_bilinear)
