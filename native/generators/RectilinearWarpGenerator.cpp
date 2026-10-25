#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

// Standalone WarpRectilinear for the OpcodeList3 host step (an OpcodeList3 that
// is not a sole WarpRectilinear). A sole WarpRectilinear is fused into Stage3
// by DngDemosaicWarp; both share the warp polynomial and bicubic expression.
class RectilinearWarp : public Halide::Generator<RectilinearWarp> {
public:
    Input<Buffer<uint16_t>> src{"src", 3};      // x, y, c
    // Per output channel, in the integer formats of warp_fixed_point.h
    // (see warp_channel_coefficient in dng_halide_utils.h).
    Input<int32_t[kWarpChannels * kWarpRadialTerms]> radial{"radial"};
    Input<int32_t[kWarpChannels * kWarpTangentialTerms]> tangential{"tangential"};
    Input<Buffer<int32_t>> tile_bounds{"tile_bounds", 3};  // bound(4), tile_x, tile_y
    Input<int32_t> center_x{"center_x"};
    Input<int32_t> center_y{"center_y"};
    Input<int32_t> inv_radius_x{"inv_radius_x"};
    Input<int32_t> inv_shift_x{"inv_shift_x"};
    Input<int32_t> inv_radius_y{"inv_radius_y"};
    Input<int32_t> inv_shift_y{"inv_shift_y"};
    Input<int32_t> radius_x{"radius_x"};
    Input<int32_t> radius_y{"radius_y"};
    Input<int32_t> tile_width{"tile_width"};
    Input<int32_t> tile_height{"tile_height"};

    Output<Buffer<uint16_t>> dst{"dst", 3};
    Func src_clamped{"src_clamped"};
    std::vector<Func> warp_terms;  // per-pixel warp terms (compute_warp_polynomial)

    void generate() {
        Var x("x"), y("y"), c("c");

        // Stage3 RGB interleaved buffers.
        src.dim(0).set_stride(3);
        src.dim(2).set_bounds(0, 3);
        src.dim(2).set_stride(1);
        tile_bounds.dim(0).set_bounds(0, 4);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);

        // Warp coordinates from the polynomial distortion shared with DngDemosaicWarp.
        const WarpCoords coords = compute_warp_polynomial(
            x, y, c,
            center_x, center_y, inv_radius_x, inv_shift_x, inv_radius_y, inv_shift_y,
            radius_x, radius_y,
            [&](int term, Expr channel) {
                return warp_channel_coefficient(radial, kWarpRadialTerms, term, channel);
            },
            [&](int term, Expr channel) {
                return warp_channel_coefficient(tangential, kWarpTangentialTerms, term, channel);
            });

        warp_terms = coords.per_pixel;

        // Clamped integer view of src for bicubic sampling. Clamps to the
        // bounds of the buffer passed in: the host passes either the whole
        // frame or a row band that contains every tap of the output tile and
        // reaches the frame edge wherever a tap does, so the clamp is exact.
        src_clamped(x, y, c) = cast<int32_t>(src(clamp(x, src.dim(0).min(), src.dim(0).min() + src.dim(0).extent() - 1),
                                               clamp(y, src.dim(1).min(), src.dim(1).min() + src.dim(1).extent() - 1),
                                               clamp(c, 0, src.dim(2).extent() - 1)));

        // Bicubic 4×4 interpolation (shared with DngDemosaicWarp).
        Expr value = build_warp_bicubic_expr(
            x, y, c, coords,
            tile_width, tile_height,
            [&](int i, Expr tx, Expr ty) { return tile_bounds(i, tx, ty); },
            tile_bounds.dim(1).extent(), tile_bounds.dim(2).extent(),
            [&](Expr sx, Expr sy, Expr sc) { return src_clamped(sx, sy, sc); });

        dst(x, y, c) = cast<uint16_t>(clamp(value, 0, 65535));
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
            for (Func term : warp_terms) {
                term.compute_at(dst, xi);
            }
        } else {
            Var yo("yo"), yi("yi");
            dst.bound(c, 0, 3)
               .reorder(c, x, y)
               .split(y, yo, yi, 32)
               .parallel(yo)
               .vectorize(x, 4);
        }
    }
};

HALIDE_REGISTER_GENERATOR(RectilinearWarp, rectilinear_warp)
