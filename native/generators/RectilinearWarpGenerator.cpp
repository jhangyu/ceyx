#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

// Standalone WarpRectilinear for the GPU opcode chain (an OpcodeList3 that is
// not a sole WarpRectilinear). A sole WarpRectilinear is fused into Stage3 by
// DngDemosaicWarp; both use the one exact warp expression
// (build_exact_warp_expr), so the output equals the DNG SDK's Apply.
class RectilinearWarp : public Halide::Generator<RectilinearWarp> {
public:
    Input<Buffer<uint16_t>> src{"src", 3};      // x, y, c
    // Argument words: ceyx_exact_warp in include/dng_warp_halide.h.
    Input<Buffer<uint32_t>> params{"params", 1};
    Input<int32_t> warp_mode{"warp_mode"};
    Input<int32_t> origin_x{"origin_x"};          // SDK bounds.l
    Input<int32_t> origin_y{"origin_y"};          // SDK bounds.t
    Input<Buffer<uint32_t>> row_terms{"row_terms", 2};  // word, buffer row
    Input<Buffer<uint32_t>> col_terms{"col_terms", 2};  // word, buffer column
    Input<Buffer<uint32_t>> weights{"weights", 1};
    Input<Buffer<uint32_t>> f32_to_u16_threshold{"f32_to_u16_threshold", 1};
    Input<Buffer<int32_t>> tile_bounds{"tile_bounds", 3};  // bound(4), tile_x, tile_y

    Output<Buffer<uint16_t>> dst{"dst", 3};
    Func src_clamped{"src_clamped"};
    ExactWarpSharedTerms shared_terms;

    void generate() {
        Var x("x"), y("y"), c("c");

        // Stage3 RGB interleaved buffers.
        src.dim(0).set_stride(3);
        src.dim(2).set_bounds(0, 3);
        src.dim(2).set_stride(1);
        // Dense 128-bit weight loads (load_dense_lanes) need a flat index.
        weights.dim(0).set_min(0).set_stride(1);
        tile_bounds.dim(0).set_bounds(0, 4);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);

        // Clamps to the bounds of the buffer passed in (the SDK's edge_repeat
        // read): the host passes either the whole frame or a row band that
        // contains every tap of the output tile and reaches the frame edge
        // wherever a tap does, so the clamp is exact.
        src_clamped(x, y, c) = cast<int32_t>(src(clamp(x, src.dim(0).min(), src.dim(0).min() + src.dim(0).extent() - 1),
                                               clamp(y, src.dim(1).min(), src.dim(1).min() + src.dim(1).extent() - 1),
                                               clamp(c, 0, src.dim(2).extent() - 1)));

        Func thresholds("thresholds");
        Var k("k");
        thresholds(k) = f32_to_u16_threshold(k);
        ExactWarpBindings in;
        in.param = [&](Expr word) { return params(word); };
        in.row = [&](int word, Expr row) { return row_terms(word, row); };
        in.col = [&](int word, Expr column) { return col_terms(word, column); };
        in.weight = [&](Expr index) { return weights(index); };
        in.thresholds = thresholds;
        // The host already clamps the tile indices into the grid; the clamp here only
        // gives Halide the bound of tile_bounds dims 1 and 2.
        in.tile_bounds = [&](int kind, Expr tx, Expr ty) {
            return tile_bounds(kind, clamp(tx, 0, tile_bounds.dim(1).extent() - 1),
                               clamp(ty, 0, tile_bounds.dim(2).extent() - 1));
        };
        in.mode = warp_mode;
        in.origin_x = origin_x;
        in.origin_y = origin_y;
        in.sample = [&](Expr sx, Expr sy, Expr sc) { return src_clamped(sx, sy, sc); };
        define_exact_warp_shared_terms(shared_terms, x, y, c, in);
        dst(x, y, c) = build_exact_warp_expr(x, y, c, in, shared_terms);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");

        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .gpu_tile(x, y, xo, yo, xi, yi, 8, 8)
               .unroll(c);
            // Once per pixel for all three channels, in the thread's registers.
            shared_terms.radius_squared.compute_at(dst, xi);
            shared_terms.tangential_sums.compute_at(dst, xi);
            shared_terms.clip_window.compute_at(dst, xi);
            // The packed first taps: fast path, then the real64 branch.
            shared_terms.tap.compute_at(dst, xi).unroll(c);
            shared_terms.tap.update().unroll(c);
        } else {
            Var yo("yo"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .split(y, yo, yi, 32)
               .parallel(yo)
               .vectorize(x, 4);
            shared_terms.tap.compute_at(dst, yi);
        }
        // Loop partitioning would search the exact-arithmetic expression for
        // boundary conditions; it finds none worth splitting and does not
        // finish in minutes.
        dst.never_partition_all();
        // One kernel per SDK branch (GetSrcPixelPosition), chosen at run time.
        dst.specialize(warp_mode == ceyx_exact_warp::kModeRadial);
        dst.specialize(warp_mode == ceyx_exact_warp::kModeTangential);
    }
};

HALIDE_REGISTER_GENERATOR(RectilinearWarp, rectilinear_warp)
