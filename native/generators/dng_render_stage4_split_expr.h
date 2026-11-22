#ifndef CEYX_DNG_RENDER_STAGE4_SPLIT_EXPR_H
#define CEYX_DNG_RENDER_STAGE4_SPLIT_EXPR_H

// Input adapter of the SPLIT (Vulkan) Stage-4 generator family.
//
// The split family has no colour arithmetic of its own: it calls the one
// Stage-4 colour body, build_dng_render_stage4_rgb8_exprs
// (dng_render_stage4_expr.h), that the Metal Stage-4 kernels and every fused
// kernel also call. Only its INPUTS differ, and this header adapts them:
//   * the source is a flat-1D interleaved buffer (split_interleaved_source_sample),
//     where the Metal family reads a 3-D buffer;
//   * the two 3x3 matrices are 1-D (index row * 3 + col), where the Metal family
//     passes 2-D [col, row] buffers.
// The colour body returns three un-Tupled Exprs, the form the Vulkan Tuple
// defect requires (ceyx_yuv420_write.h, D2 note).

#include "Halide.h"
#include "dng_render_stage4_expr.h"

namespace ceyx {

// The input-side interleaved gather every split kernel reads its source
// with. `column`/`row` are absolute coordinates in the flat-1D interleaved
// buffer, i.e. any crop offset is already added. The clamp is to the bound
// element range [min, min + extent - 1], so a host segment may bind only the
// elements its output tile reads (whole buffer: min 0, the full range).
template <typename SrcInput1D, typename IntScalar>
Halide::Expr split_interleaved_source_sample(SrcInput1D& src_rgb,
                                             IntScalar& src_row_stride_px,
                                             Halide::Expr column,
                                             Halide::Expr row,
                                             Halide::Expr channel) {
    using namespace Halide;
    Expr base = (row * src_row_stride_px + column) * 3;
    Expr min_idx = src_rgb.dim(0).min();
    Expr max_idx = min_idx + src_rgb.dim(0).extent() - 1;
    return src_rgb(clamp(base + channel, min_idx, max_idx));
}

// The shared colour body on the split family's inputs. `sample(column, row,
// channel)` receives the unoriented coordinate clamped to [0, sample_extent);
// the caller adds any crop offset. `source_pixel` is the source element type
// (uint16 or float32, see build_dng_render_stage4_rgb8_exprs). The three results are the channel values,
// born int32 in [0, 255]; consumers that need bytes narrow at their own store.
template <typename SampleFn, typename BufferInput1D, typename PackedInput1D,
          typename IntScalar, typename FloatScalar>
void build_dng_render_stage4_split_rgb8(
    Halide::Var x, Halide::Var y,
    SampleFn sample,
    Halide::Expr sample_extent_x,
    Halide::Expr sample_extent_y,
    FloatScalar& src_scale,
    IntScalar& orient_a_x, IntScalar& orient_b_x, IntScalar& orient_c_x,
    IntScalar& orient_a_y, IntScalar& orient_b_y, IntScalar& orient_c_y,
    PackedInput1D& exp_ramp,
    PackedInput1D& tone_curve,
    PackedInput1D& encode_gamma,
    BufferInput1D& camera_white,
    BufferInput1D& camera_to_rgb,
    BufferInput1D& rgb_to_final,
    PackedInput1D& huesat_table,
    PackedInput1D& huesat_encode,
    PackedInput1D& huesat_decode,
    IntScalar& huesat_hue_div,
    IntScalar& huesat_sat_div,
    IntScalar& huesat_val_div,
    IntScalar& huesat_has_table,
    IntScalar& huesat_has_encoding,
    PackedInput1D& look_table,
    PackedInput1D& look_encode,
    PackedInput1D& look_decode,
    IntScalar& look_hue_div,
    IntScalar& look_sat_div,
    IntScalar& look_val_div,
    IntScalar& look_has_table,
    IntScalar& look_has_encoding,
    Halide::Expr& out8_r, Halide::Expr& out8_g, Halide::Expr& out8_b,
    const Halide::Type &source_pixel = Halide::UInt(16)) {
    using namespace Halide;
    Var column("matrix_column"), row("matrix_row");
    Func camera_to_rgb_2d("camera_to_rgb_2d"), rgb_to_final_2d("rgb_to_final_2d");
    camera_to_rgb_2d(column, row) = camera_to_rgb(row * 3 + column);
    rgb_to_final_2d(column, row) = rgb_to_final(row * 3 + column);

    Expr encoded_r, encoded_g, encoded_b;
    build_dng_render_stage4_rgb8_exprs(
        x, y, sample, sample_extent_x, sample_extent_y, src_scale,
        orient_a_x, orient_b_x, orient_c_x,
        orient_a_y, orient_b_y, orient_c_y,
        exp_ramp, tone_curve, encode_gamma, camera_white,
        camera_to_rgb_2d, rgb_to_final_2d,
        huesat_table, huesat_encode, huesat_decode,
        huesat_hue_div, huesat_sat_div, huesat_val_div,
        huesat_has_table, huesat_has_encoding,
        look_table, look_encode, look_decode,
        look_hue_div, look_sat_div, look_val_div,
        look_has_table, look_has_encoding,
        encoded_r, encoded_g, encoded_b, source_pixel);
    // The encoded values are clamped to [0.0f, 255.0f], so cast<int32_t>
    // yields the same integer cast<uint8_t> would (dng_render_stage4_expr.h).
    out8_r = cast<int32_t>(encoded_r);
    out8_g = cast<int32_t>(encoded_g);
    out8_b = cast<int32_t>(encoded_b);
}

}  // namespace ceyx

#endif  // CEYX_DNG_RENDER_STAGE4_SPLIT_EXPR_H
