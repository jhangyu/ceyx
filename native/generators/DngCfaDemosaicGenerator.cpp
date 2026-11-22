#include "Halide.h"
#include "dng_cfa_table_demosaic_expr.h"
#include "dng_halide_utils.h"

using namespace Halide;

// Stage 3 demosaic of every rectangular CFA (2x2 Bayer, 2x2 four-colour, 6x6
// X-Trans) from a per-phase kernel table: dng_cfa_table_demosaic_expr.h.
class DngCfaDemosaic : public Halide::Generator<DngCfaDemosaic> {
public:
    // uint16, or float32 for a float Stage 2 (the SDK demosaics its floats
    // unscaled into a float Stage 3).
    GeneratorParam<Type> pixel{"pixel", UInt(16)};
    Input<Buffer<>> mosaic{"mosaic"};  // x, y CFA mosaic; type and dimensions: configure()
    // DngCfaInterpolationTable::packed: (field, tap, plane, phase), dense.
    Input<Buffer<int32_t, 4>> taps{"taps"};
    // DngCfaInterpolationTable::counts: (plane, phase).
    Input<Buffer<int32_t, 2>> counts{"counts"};
    Input<int32_t> pattern_columns{"pattern_columns"};
    Input<int32_t> pattern_rows{"pattern_rows"};
    // Full mosaic extent: the host may pass a row/column crop of the mosaic
    // (segmented dispatch), so the edge repeat must not use the crop extent.
    Input<int32_t> width{"width"};
    Input<int32_t> height{"height"};
    Output<Buffer<>> output{"output"};  // x, y, colour plane, interleaved; the pixel type

    void configure() {
        configure_stage3_pixel(pixel, mosaic, output, "dng_cfa_demosaic");
    }

    void generate() {
        Var x("x"), y("y"), c("c");

        mosaic.dim(0).set_stride(1);
        taps.dim(0).set_stride(1);
        counts.dim(0).set_stride(1);
        output.dim(2).set_min(0);
        output.dim(2).set_stride(1);
        output.dim(0).set_stride(output.dim(2).extent());

        Func sample("sample");
        Var sample_x("sample_x"), sample_y("sample_y");
        sample(sample_x, sample_y) = mosaic(sample_x, sample_y);

        output(x, y, c) = build_cfa_table_demosaic_expr(x, y, c, sample, taps, counts, pattern_columns,
                                                        pattern_rows, width, height, pixel);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");
        Expr planes = output.dim(2).extent();

        // The emulated float32 chain has selects loop partitioning would try
        // to prove (sdk_f64_exact.h compile-time note).
        output.reorder(c, x, y).never_partition_all();
        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            for (int specialized_planes : {3, 4}) {
                output.specialize(planes == specialized_planes)
                    .gpu_tile(x, y, xo, yo, xi, yi, 16, 16)
                    .unroll(c);
            }
        } else {
            Var yo("yo"), yi("yi");
            for (int specialized_planes : {3, 4}) {
                output.specialize(planes == specialized_planes)
                    .split(y, yo, yi, 32)
                    .parallel(yo)
                    .vectorize(x, 8)
                    .unroll(c);
            }
        }
        output.specialize_fail("dng_cfa_demosaic: output colour plane extent must be 3 or 4");
    }
};

HALIDE_REGISTER_GENERATOR(DngCfaDemosaic, dng_cfa_demosaic)
