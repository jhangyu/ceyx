#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

// Bilinear demosaic fused with the one exact WarpRectilinear expression
// (build_exact_warp_expr, shared with RectilinearWarp): the output equals the
// DNG SDK's WarpRectilinear Apply on the demosaiced image.
class DngDemosaicWarp : public Halide::Generator<DngDemosaicWarp> {
public:
    Input<Buffer<uint16_t>> src{"src", 2};      // x, y Bayer CFA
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

    Output<Buffer<uint16_t>> dst{"dst", 3};

    Func demosaic{"demosaic"};
    Func demosaic_local{"demosaic_local"};
    Func rgb_clamped{"rgb_clamped"};
    ExactWarpSharedTerms shared_terms;

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(1);
        // Dense 128-bit weight loads (load_dense_lanes) need a flat index.
        weights.dim(0).set_min(0).set_stride(1);
        tile_bounds.dim(0).set_bounds(0, 4);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);

        Expr width = mosaic_width;
        Expr height = mosaic_height;

        // Bilinear demosaic (shared with DngDemosaicGenerator).
        auto cfa_sample = [&](Expr sx, Expr sy) {
            Expr mx = map_repeat_coord(sx, width);
            Expr my = map_repeat_coord(sy, height);
            return src(mx, my);
        };
        demosaic(x, y, c) = build_demosaic_expr(x, y, c, cfa_sample, red_x, red_y);
        // Local-origin view of the tap region: the materialized frame covers
        // only [tap_x_min, tap_x_max] x [tap_y_min, tap_y_max] and its
        // allocation min stays literal 0 (see the W6 H6 note in schedule()).
        // CFA parity still uses absolute coordinates.
        demosaic_local(x, y, c) = demosaic(x + tap_x_min, y + tap_y_min, c);

        // The demosaiced image clamped to the tap region (equal to the clamp
        // to the whole frame, the SDK's edge_repeat read: see warpTapRect).
        rgb_clamped(x, y, c) = cast<int32_t>(demosaic_local(clamp(x, tap_x_min, tap_x_max) - tap_x_min,
                                                          clamp(y, tap_y_min, tap_y_max) - tap_y_min,
                                                          clamp(c, 0, 2)));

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
        in.sample = [&](Expr sx, Expr sy, Expr sc) { return rgb_clamped(sx, sy, sc); };
        define_exact_warp_shared_terms(shared_terms, x, y, c, in);
        dst(x, y, c) = build_exact_warp_expr(x, y, c, in, shared_terms);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");
        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            // [W1 materialization] compute_root demosaic into a 3D device buffer so
            // the bicubic warp samples a precomputed plane instead of running the
            // 144 gather/px demosaic per tap.
            // [W6 H6 fix] align_bounds(x/y, 8, 0) forces this materialized allocation's
            // buffer min to literal 0 (no halo-derived min expression). The default
            // TailStrategy otherwise emits a non-trivial min (max(min(src.ext,8),1)+-8
            // form) that Vulkan/Adreno mishandles as a buffer-head device base offset,
            // corrupting the first rows of the R plane.
            Var dxo("dxo"), dyo("dyo"), dxi("dxi"), dyi("dyi");
            demosaic_local.compute_root()
                    .bound(c, 0, 3)
                    .reorder(c, x, y)
                    .align_bounds(x, 8, 0)
                    .align_bounds(y, 8, 0)
                    .gpu_tile(x, y, dxo, dyo, dxi, dyi, 8, 8)
                    .unroll(c);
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
            demosaic.compute_root()
                    .bound(c, 0, 3)
                    .reorder(c, x, y)
                    .split(y, Var("dyo"), Var("dyi"), 32)
                    .parallel(Var("dyo"))
                    .vectorize(x, 8);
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

HALIDE_REGISTER_GENERATOR(DngDemosaicWarp, dng_demosaic_warp)
