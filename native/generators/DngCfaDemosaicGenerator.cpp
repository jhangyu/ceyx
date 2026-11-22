#include <sstream>
#include <vector>

#include "Halide.h"
#include "dng_cfa_table_demosaic_expr.h"
#include "dng_halide_utils.h"

using namespace Halide;

// Stage 3 demosaic of every rectangular CFA (2x2 Bayer, 2x2 four-colour, 6x6
// X-Trans) from a per-phase kernel table: dng_cfa_table_demosaic_expr.h.
// Archives: period 0 (any pattern up to 8x8, runtime size) and 2 (2x2
// patterns: table as kernel scalars, uint16 one 2x2 block per GPU thread).
class DngCfaDemosaic : public Halide::Generator<DngCfaDemosaic> {
public:
    // uint16, or float32 for a float Stage 2 (the SDK demosaics its floats
    // unscaled into a float Stage 3).
    GeneratorParam<Type> pixel{"pixel", UInt(16)};
    // 0 = pattern size from pattern_columns / pattern_rows; 2 = a 2x2 pattern
    // at compile time (the host picks the archive).
    GeneratorParam<int> period{"period", 0};
    // Tap slots evaluated per (phase, plane); the host refuses a table with a
    // count above it.
    GeneratorParam<int> slots{"slots", 4};
    Input<Buffer<>> mosaic{"mosaic"};  // x, y CFA mosaic; type and dimensions: configure()
    // (word, tap, plane, phase), dense: word 0 packed tap, word 1 float32 weight bits.
    Input<Buffer<int32_t, 4>> taps{"taps"};
    // DngCfaInterpolationTable::counts: (plane, phase).
    Input<Buffer<int32_t, 2>> counts{"counts"};
    // Period 2 only (size via table_scalars.size): packed | active << 19,
    // index ((phase * 4 + plane) * slots + tap); empty for period 0.
    Input<int32_t[]> table_scalars{"table_scalars"};
    Input<int32_t> pattern_columns{"pattern_columns"};
    Input<int32_t> pattern_rows{"pattern_rows"};
    // Full mosaic extent: the host may pass a row/column crop of the mosaic
    // (segmented dispatch), so the edge repeat must not use the crop extent.
    Input<int32_t> width{"width"};
    Input<int32_t> height{"height"};
    Output<Buffer<>> output{"output"};  // x, y, colour plane, interleaved; the pixel type

    void configure() {
        configure_stage3_pixel(pixel, mosaic, output, "dng_cfa_demosaic");
        const int slot_count = slots;
        if (slot_count < 1 || slot_count > ceyx_cfa_table::kMaximumTaps) {
            std::ostringstream message;
            message << "dng_cfa_demosaic: slots must be 1.." << ceyx_cfa_table::kMaximumTaps << ", got " << slot_count;
            throw CompileError(message.str());
        }
    }

    void generate() {
        using namespace ceyx_cfa_table;
        Var x("x"), y("y"), c("c");

        const int period_size = period;
        const int slot_count = slots;
        const size_t expected_scalars =
            period_size == 2 ? static_cast<size_t>(period_size * period_size * kScalarPlanes * slot_count) : 0;
        if (table_scalars.size() != expected_scalars) {
            std::ostringstream message;
            message << "dng_cfa_demosaic: table_scalars.size must be " << expected_scalars << " for period "
                    << period_size << " and slots " << slot_count << ", got " << table_scalars.size();
            throw CompileError(message.str());
        }
        std::vector<Expr> scalars;
        for (size_t index = 0; index < table_scalars.size(); ++index) {
            scalars.push_back(table_scalars[index]);
        }

        mosaic.dim(0).set_stride(1);
        taps.dim(0).set_bounds(0, kTapWords);
        taps.dim(0).set_stride(1);
        taps.dim(1).set_bounds(0, slot_count);
        counts.dim(0).set_stride(1);
        output.dim(2).set_min(0);
        output.dim(2).set_stride(1);
        output.dim(0).set_stride(output.dim(2).extent());

        Func sample("sample");
        Var sample_x("sample_x"), sample_y("sample_y");
        sample(sample_x, sample_y) = mosaic(sample_x, sample_y);

        shape = cfa_table_shape(period_size, x, y, pattern_columns, pattern_rows, width, height);
        // uint16 period 2 on a GPU: each thread computes one 2x2 block, so every
        // unrolled pixel has one phase for the whole launch, its table scalars
        // are uniform and the block reads one shared sample window. Not
        // float32: 12 emulated chains per thread spill registers (measured
        // 5.4x on Mali).
        block = get_target().has_gpu_feature() && period_size == 2 && pixel == UInt(16);
        if (block) {
            window = cfa_table_window(sample, shape, width, height);
            window_fits = cfa_table_window_fits(scalars, slot_count, output.dim(2).extent());
        }
        output(x, y, c) = build_cfa_table_demosaic_expr(x, y, c, sample, taps, counts, scalars, shape, width,
                                                        height, slot_count, pixel, window, window_fits,
                                                        float_accumulator);
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");
        Expr planes = output.dim(2).extent();

        // The emulated float32 chain has selects loop partitioning would try
        // to prove (sdk_f64_exact.h compile-time note).
        output.reorder(c, x, y).never_partition_all();
        const bool gpu = get_target().has_gpu_feature();
        // GPU tiles guard their tail: the default (shift inwards) starts the
        // last tile at extent - tile, which is negative for an image smaller
        // than one tile, and without asserts those threads write before the
        // row they belong to (an 8x8 image overwrote pixel (0, 0)).
        auto apply = [&](Stage stage) {
            if (block) {
                const int block_size = period;
                Var xb("xb"), yb("yb"), xi("xi"), yi("yi"), xo("xo"), yo("yo"), xt("xt"), yt("yt");
                stage.split(x, xb, xi, block_size, TailStrategy::GuardWithIf)
                    .split(y, yb, yi, block_size, TailStrategy::GuardWithIf)
                    .reorder(c, xi, yi, xb, yb)
                    .gpu_tile(xb, yb, xo, yo, xt, yt, 16 / block_size, 16 / block_size, TailStrategy::GuardWithIf)
                    .unroll(xi)
                    .unroll(yi)
                    .unroll(c);
            } else if (gpu) {
                Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
                stage.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf).unroll(c);
            } else {
                Var yo("yo"), yi("yi");
                stage.split(y, yo, yi, 32).parallel(yo).unroll(c);
                // float32 computes its tap accumulator per point, inside x.
                if (pixel == UInt(16)) {
                    stage.vectorize(x, 8);
                }
            }
        };
        // Each schedule goes on the Stage specialize() returns, never on the
        // base after it (the specialized branch would keep no GPU loops).
        for (int specialized_planes : {3, 4}) {
            if (block) {
                apply(output.specialize(planes == specialized_planes && shape.edge_fast && window_fits));
            }
            apply(output.specialize(planes == specialized_planes && shape.edge_fast));
            apply(output.specialize(planes == specialized_planes));
        }
        output.specialize_fail("dng_cfa_demosaic: output colour plane extent must be 3 or 4");
        if (pixel == Float(32)) {
            // Per output point (inside the unrolled plane loop of one thread), so
            // the emulated tap update is a per-thread branch.
            float_accumulator.compute_at(output, c);
        }
        if (block) {
            // The 4x4 window of one block in registers, read once per thread.
            window.compute_at(output, Var("xt"))
                .store_in(MemoryType::Register)
                .unroll(window.args()[0])
                .unroll(window.args()[1]);
        }
    }

private:
    ceyx_cfa_table::CfaTableShape shape;
    Func float_accumulator{"float_accumulator"};
    bool block = false;
    Func window;
    Expr window_fits;
};

HALIDE_REGISTER_GENERATOR(DngCfaDemosaic, dng_cfa_demosaic)
