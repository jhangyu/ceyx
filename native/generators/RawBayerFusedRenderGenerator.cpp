// Fused generic-RAW Bayer pipeline: CFA mosaic -> display-referred RGBA8, in
// ONE kernel, with no full-frame RGB16 intermediate ever allocated.
//
// WHAT THIS REPLACES
// ------------------
// The two-stage path runs raw_bayer_demosaic into a ~139-245 MB per-lane
// interleaved RGB16 Stage-3 buffer, then runs dng_render_stage4 out of it.
// That intermediate is the single largest per-lane allocation in the decode
// and it exists only to carry data between two kernels. Fusing the two removes
// the buffer outright rather than shrinking it.
//
// WHY THE ARITHMETIC IS NOT COPIED HERE
// --------------------------------------
// The colour arithmetic is NOT duplicated in this file. It lives once in
// dng_render_stage4_expr.h and is called by both this generator and
// DngRenderStage4, so a future colour-science fix cannot land in one and miss
// the other. That extraction was proven inert: dng_render_stage4.a is
// byte-identical across it (SHA-256 frozen before, compared after). Likewise the demosaic taps
// come from build_demosaic_expr() in dng_halide_utils.h, the same helper the
// two-stage kernel uses.
// The only thing this file contributes is the SEAM and the SCHEDULE.
//
// BACKEND PARITY -- there is deliberately no platform guard in here
// -----------------------------------------------------------------
// The campaign's rule forbids sending one platform down a different path.
// Nothing below branches on get_target().os or on a Vulkan feature: the same
// kernel shape is emitted for every backend. That is possible because the
// extracted colour arithmetic contains no layout decision, and because the
// fused kernel's source is a 2D mosaic -- so the dense-planar src workaround
// that the two-stage Vulkan path needs for its 3D interleaved Stage-3 input
// does not arise here at all.
//
// WHY NOTHING IS STAGED IN SHARED MEMORY -- measured, not chosen
// ---------------------------------------------------------------
// The obvious fused schedule stages the normalized mosaic on-chip, exactly as
// RawBayerDemosaicGenerator does. It was tried FIRST and it does not survive
// backend parity:
//   Metal  lowers it fine.
//   Vulkan refuses outright -- "Dynamic workgroup sizes require Vulkan v1.3+".
// The cause is structural, not a tuning knob. In the two-stage kernel the
// demosaic output coordinate IS the Stage-3 coordinate, so one output tile
// needs a statically-known 18x18 halo. Here the render reads through the EXIF
// orientation affine, whose six coefficients are RUNTIME scalars on purpose
// (one archive serves all eight orientations; see DngRenderGenerator.cpp).
// Halide cannot bound a runtime affine at compile time, so the staged extent
// becomes dynamic -- the Metal statement literally frees a variable named
// "normalized.0.shared_size". Metal tolerates a dynamic threadgroup size;
// Vulkan below v1.3 does not.
// Staging here and not there would be precisely the platform divergence this
// campaign forbids, so nothing is staged on EITHER backend. Both targets emit
// ONE dispatch with zero shared memory -- same source, same shape.
// This costs no redundant compute for the same reason the Android Stage-4
// kernel is fully inlined: unroll(c) plus the select folds c per copy and CSE
// shares the c-independent body.
//
// THE HARD CONSTRAINT IF A PRODUCER IS EVER STAGED HERE
// ------------------------------------------------------
// Any Func materialised at a GPU loop level becomes an array in the Workgroup
// storage class, and the Adreno Vulkan driver miscompiles that array when its
// element type is narrower than 32 bits -- SILENTLY, with a zero return code
// (measured; see DngRenderGenerator.cpp's note on the split kernel). So every
// producer this schedule stages is >= 32 bits wide, and any producer added in
// future must keep that width.
// In particular `rendered_rgb` is a Tuple of three uint8_t, so it could never
// be staged here as-is even if the bounds problem above were solved.
#include "Halide.h"
#include "ceyx_yuv420_write.h"
#include "dng_halide_utils.h"
#include "dng_render_stage4_expr.h"

using namespace Halide;

class RawBayerFusedRender : public Halide::Generator<RawBayerFusedRender> {
public:
    // Sub-tile tail safety, same default and same reason as DngRenderStage4:
    // with -no_asserts-no_bounds_query the default tail strategy writes a full
    // tile into a smaller buffer.
    GeneratorParam<bool> guard_tail{"guard_tail", true};

    // --- demosaic side, matching RawBayerDemosaicGenerator's inputs ---
    Input<Buffer<uint16_t>> src{"src", 2};      // x, y CFA mosaic
    Input<int32_t> red_x{"red_x"};
    Input<int32_t> red_y{"red_y"};
    Input<Buffer<float>> black{"black", 2};     // black repeat tile
    Input<float> inv_range{"inv_range"};        // 65535 / (white - black_max)

    // CROP SEAM -- load-bearing for byte-identity, see the note below.
    // The two-stage path demosaics the FULL mosaic plane and only then crops
    // the Stage-3 result. Cropping the mosaic instead would change the CFA
    // phase and, more subtly, change map_repeat_coord's boundary wrap at the
    // crop edge: raw_sample.arw is a 6048-wide plane cropped to 6024, so the
    // two-stage kernel reads REAL pixels at x=6024..6047 when demosaicing
    // x=6023, whereas a cropped mosaic would wrap there. So the mosaic is
    // passed whole and the render's read is offset by these instead.
    Input<int32_t> crop_x{"crop_x"};
    Input<int32_t> crop_y{"crop_y"};
    // The CROPPED extents. These drive the render's clamp, so it matches the
    // two-stage clamp against the cropped Stage-3 view exactly, while the
    // demosaic's own boundary logic keeps using the full plane extents.
    Input<int32_t> src_w{"src_w"};
    Input<int32_t> src_h{"src_h"};

    // --- render side, sliced verbatim from DngRenderGenerator.cpp ---
    Input<float> src_scale{"src_scale"};            // usually 1 / 65535
    // Fused EXIF orientation (affine form).
    // RUNTIME scalars, not GeneratorParams: one archive serves all 8 cases.
    // ux = a_x*x + b_x*y + c_x, uy = a_y*x + b_y*y + c_y. The host derives all
    // six with ceyx_orient_affine_coeffs(); the unoriented extents are folded
    // into the c terms, so the kernel never sees an orientation value.
    Input<int32_t> orient_a_x{"orient_a_x"};
    Input<int32_t> orient_b_x{"orient_b_x"};
    Input<int32_t> orient_c_x{"orient_c_x"};
    Input<int32_t> orient_a_y{"orient_a_y"};
    Input<int32_t> orient_b_y{"orient_b_y"};
    Input<int32_t> orient_c_y{"orient_c_y"};
    Input<Buffer<void, 1>> exp_ramp{"exp_ramp"}; // packed curve, 4098 words
    Input<Buffer<void, 1>> tone_curve{"tone_curve"}; // packed curve, 4098 words
    Input<Buffer<void, 1>> encode_gamma{"encode_gamma"}; // packed curve, 4098 words
    Input<Buffer<float>> camera_white{"camera_white", 1}; // 3
    Input<Buffer<float>> camera_to_rgb{"camera_to_rgb", 2}; // [col, row] 3x3
    Input<Buffer<float>> rgb_to_final{"rgb_to_final", 2};   // [col, row] 3x3
    Input<Buffer<void, 1>> huesat_table{"huesat_table"}; // packed map, 2 words per node
    Input<Buffer<void, 1>> huesat_encode{"huesat_encode"}; // packed curve, 4098 words
    Input<Buffer<void, 1>> huesat_decode{"huesat_decode"}; // packed curve, 4098 words
    Input<int32_t> huesat_hue_div{"huesat_hue_div"};
    Input<int32_t> huesat_sat_div{"huesat_sat_div"};
    Input<int32_t> huesat_val_div{"huesat_val_div"};
    Input<int32_t> huesat_has_table{"huesat_has_table"};
    Input<int32_t> huesat_has_encoding{"huesat_has_encoding"};
    Input<Buffer<void, 1>> look_table{"look_table"}; // packed map, 2 words per node
    Input<Buffer<void, 1>> look_encode{"look_encode"}; // packed curve, 4098 words
    Input<Buffer<void, 1>> look_decode{"look_decode"}; // packed curve, 4098 words
    Input<int32_t> look_hue_div{"look_hue_div"};
    Input<int32_t> look_sat_div{"look_sat_div"};
    Input<int32_t> look_val_div{"look_val_div"};
    Input<int32_t> look_has_table{"look_has_table"};
    Input<int32_t> look_has_encoding{"look_has_encoding"};
    // Pixel order of dst: 0 = RGBA, non-zero = BGRA (stage4_rgba8_channel).
    Input<int32_t> output_blue_first{"output_blue_first"};
    Output<Buffer<uint8_t>> dst{"dst", 3};      // x, y, c (RGBA8 interleaved)

    // Staged 32-bit on purpose -- see the header comment. uint16_t is the
    // natural type and is miscompiled in Workgroup storage on Adreno.
    // Widening is bit-exact: the value is clamped to [0, 65535] before the
    // cast, and the demosaic taps narrow it straight back.
    Func normalized{"normalized"};
    // Left INLINE (never scheduled): reading it inlines the 9-tap demosaic
    // over `normalized`, which is the shape the two-stage kernel already ships
    // and which has passed the Adreno device gate.
    Func demosaiced{"demosaiced"};
    Func rendered_rgb{"rendered_rgb"};

    // The colour tables take their element type from the target: 64-bit
    // packed words, or float32 halves of the same bytes where the target has
    // no 64-bit integers (stage4_packed_colour_table_layout.h).
    void configure() {
        ceyx::stage4_colour_table_layout::set_table_element_types(
            get_target(), exp_ramp, tone_curve, encode_gamma,
            huesat_table, huesat_encode, huesat_decode,
            look_table, look_encode, look_decode);
    }

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(1);
        // Interleaved RGBA8 out, alpha written in-kernel. Same layout on every
        // backend: the interleaved dst construct was re-verified safe on
        // Halide v21 Vulkan (Adreno 750) for a kernel of this shape.
        dst.dim(0).set_stride(4);
        dst.dim(2).set_bounds(0, 4);
        dst.dim(2).set_stride(1);

        Expr width = src.dim(0).extent();
        Expr height = src.dim(1).extent();
        Expr bw = max(black.dim(0).extent(), 1);
        Expr bh = max(black.dim(1).extent(), 1);

        {
            Expr mx = map_repeat_coord(x, width);
            Expr my = map_repeat_coord(y, height);
            Expr level = black(mx % bw, my % bh);
            Expr norm = (cast<float>(src(mx, my)) - level) * inv_range;
            normalized(x, y) = cast<uint32_t>(clamp(norm, 0.0f, 65535.0f));
        }

        auto sample_normalized = [&](Expr sx, Expr sy) {
            return cast<uint16_t>(normalized(sx, sy));
        };
        demosaiced(x, y, c) =
            build_demosaic_expr(x, y, c, sample_normalized, red_x, red_y);

        // THE SEAM. In the two-stage pipeline this read came from a
        // materialised Stage-3 buffer; here it is the demosaic itself, so the
        // intermediate never exists. The arithmetic on the far side is
        // byte-for-byte the same code the two-stage kernel runs.
        ceyx::build_dng_render_stage4_rgb(
            x, y,
            [&](Expr sample_x, Expr sample_y, int channel) {
                return demosaiced(sample_x + crop_x, sample_y + crop_y, channel);
            },
            src_w, src_h, src_scale,
            orient_a_x, orient_b_x, orient_c_x,
            orient_a_y, orient_b_y, orient_c_y,
            exp_ramp, tone_curve, encode_gamma, camera_white,
            camera_to_rgb, rgb_to_final,
            huesat_table, huesat_encode, huesat_decode,
            huesat_hue_div, huesat_sat_div, huesat_val_div,
            huesat_has_table, huesat_has_encoding,
            look_table, look_encode, look_decode,
            look_hue_div, look_sat_div, look_val_div,
            look_has_table, look_has_encoding,
            rendered_rgb);

        dst(x, y, c) = ceyx::stage4_rgba8_channel(
            c, rendered_rgb(x, y)[0], rendered_rgb(x, y)[1], rendered_rgb(x, y)[2],
            output_blue_first);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");

        if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            dst.bound(c, 0, 4)
               .reorder(c, x, y);
            if (guard_tail) {
                dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16,
                             TailStrategy::GuardWithIf);
            } else {
                dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16);
            }
            dst.unroll(c);
            // 16x16 is the production tile the tile-bench measured. 32x32 was
            // faster there but was never validated against threadgroup-memory
            // and occupancy limits on smaller Apple GPUs, so changing it is a
            // separate, measured decision.
            // normalized is deliberately NOT staged here. See the header note
            // "WHY NOTHING IS STAGED": the render gathers through a RUNTIME
            // orientation affine, so a staged producer's extent is not known
            // at compile time, and Vulkan refuses a dynamic workgroup size.
        } else {
            Var yo("yo"), yi("yi");
            dst.bound(c, 0, 4)
               .reorder(c, x, y)
               .split(y, yo, yi, 32)
               .parallel(yo)
               .vectorize(x, 8)
               .unroll(c);
            normalized.compute_at(dst, yo)
                      .vectorize(x, 8);
        }
    }
};

// =============================================================================
// The yuv420 OUTPUT VARIANT of the fused kernel.
//
// WHY A SECOND CLASS AND NOT A GeneratorParam: a Halide generator cannot switch
// output ARITY on a GeneratorParam, and yuv420 is three outputs where RGBA8 is
// one. Same reason the two arm-B yuv420 classes are separate
// (DngRenderGenerator.cpp:1599-1638). Format selection is therefore the HOST
// choosing which AOT entry to call; it is never an Expr inside a kernel.
//
// WHAT IS SHARED -- which is the whole point:
//   * the demosaic taps      -- build_demosaic_expr (dng_halide_utils.h)
//   * the colour arithmetic  -- ceyx::build_dng_render_stage4_rgb
//                               (dng_render_stage4_expr.h)
//   * the plane write        -- ceyx::build_yuv420_planes
//                               (ceyx_yuv420_write.h), the same body arm B
//                               calls, so the two arms CANNOT differ in HOW
//                               yuv420 is written. Test Y7 is the mechanical
//                               check on that claim.
//   * the plane schedule     -- ceyx::schedule_yuv420_planes, likewise one body.
// The only thing not shared with the rgba8 sibling above is the final store,
// which is exactly the difference the two formats ARE.
//
// BACKEND PARITY: no platform guard here either. The selector is FORMAT (which
// entry the host calls) and the kernel shape is identical on Metal and Vulkan,
// for the same reasons the rgba8 sibling's header comment gives.
//
// TYPE RULES, both load-bearing and both paid for on device this campaign:
//   (a) 304e3abd -- never birth a colour channel in an 8/16-bit type on the
//       yuv420 path. The channel is born int32 in generate(), and
//       the ONLY narrow type on the path is the uint8 plane store itself,
//       which is never an arithmetic operand.
//
//       THIS COMMENT PREVIOUSLY CLAIMED COMPLIANCE AND WAS WRONG, which is
//       recorded here rather than tidied away because the false claim is what
//       kept the real defect hidden for four rounds. It read: "Nothing here
//       births one: build_dng_render_stage4_rgb is the sibling's verbatim, and
//       build_yuv420_planes immediately casts each channel to int32 before any
//       arithmetic." The second half is true and irrelevant -- casting to int32
//       at the CONSUMER does not undo a birth that already happened at the
//       PRODUCER. dng_render_stage4_expr.h ended in cast<uint8_t>(...), so the
//       channel was in fact born uint8 and then widened, which is exactly the
//       shape the rule forbids. A reasoning-only verification reached the
//       wrong answer for this reason; the rule is now satisfied structurally.
//   (b) a Func materialised at a GPU loop level becomes a Workgroup
//       array and this driver miscompiles it below 32 bits, silently. NOTHING
//       is staged here on the GPU path (schedule_yuv420_planes has no
//       compute_at, and `normalized` -- which IS 32-bit by rule (b) already --
//       is only staged on the CPU path).
// =============================================================================
class RawBayerFusedRenderYuv420
    : public Halide::Generator<RawBayerFusedRenderYuv420> {
public:
    GeneratorParam<bool> guard_tail{"guard_tail", true};

    // Input list is RawBayerFusedRender's verbatim -- same order, same names,
    // same shapes -- so the host's argument list differs between the two
    // entries only in the destination tail.
    Input<Buffer<uint16_t>> src{"src", 2};
    Input<int32_t> red_x{"red_x"};
    Input<int32_t> red_y{"red_y"};
    Input<Buffer<float>> black{"black", 2};
    Input<float> inv_range{"inv_range"};
    Input<int32_t> crop_x{"crop_x"};
    Input<int32_t> crop_y{"crop_y"};
    Input<int32_t> src_w{"src_w"};
    Input<int32_t> src_h{"src_h"};
    Input<float> src_scale{"src_scale"};
    Input<int32_t> orient_a_x{"orient_a_x"};
    Input<int32_t> orient_b_x{"orient_b_x"};
    Input<int32_t> orient_c_x{"orient_c_x"};
    Input<int32_t> orient_a_y{"orient_a_y"};
    Input<int32_t> orient_b_y{"orient_b_y"};
    Input<int32_t> orient_c_y{"orient_c_y"};
    Input<Buffer<void, 1>> exp_ramp{"exp_ramp"};
    Input<Buffer<void, 1>> tone_curve{"tone_curve"};
    Input<Buffer<void, 1>> encode_gamma{"encode_gamma"};
    Input<Buffer<float>> camera_white{"camera_white", 1};
    Input<Buffer<float>> camera_to_rgb{"camera_to_rgb", 2};
    Input<Buffer<float>> rgb_to_final{"rgb_to_final", 2};
    Input<Buffer<void, 1>> huesat_table{"huesat_table"};
    Input<Buffer<void, 1>> huesat_encode{"huesat_encode"};
    Input<Buffer<void, 1>> huesat_decode{"huesat_decode"};
    Input<int32_t> huesat_hue_div{"huesat_hue_div"};
    Input<int32_t> huesat_sat_div{"huesat_sat_div"};
    Input<int32_t> huesat_val_div{"huesat_val_div"};
    Input<int32_t> huesat_has_table{"huesat_has_table"};
    Input<int32_t> huesat_has_encoding{"huesat_has_encoding"};
    Input<Buffer<void, 1>> look_table{"look_table"};
    Input<Buffer<void, 1>> look_encode{"look_encode"};
    Input<Buffer<void, 1>> look_decode{"look_decode"};
    Input<int32_t> look_hue_div{"look_hue_div"};
    Input<int32_t> look_sat_div{"look_sat_div"};
    Input<int32_t> look_val_div{"look_val_div"};
    Input<int32_t> look_has_table{"look_has_table"};
    Input<int32_t> look_has_encoding{"look_has_encoding"};

    // Y, Cb, Cr. Extents are the caller's: w x h and ceil(w/2) x ceil(h/2).
    // The HOST computes the three plane offsets into one contiguous
    // destination, exactly as on arm B -- the kernel decides no layout.
    Output<Buffer<uint8_t>> y_plane{"y_plane", 2};
    Output<Buffer<uint8_t>> cb_plane{"cb_plane", 2};
    Output<Buffer<uint8_t>> cr_plane{"cr_plane", 2};

    Func normalized{"normalized"};
    Func demosaiced{"demosaiced"};
    // NOTE: deliberately NO `rendered_rgb` Func member here, unlike the rgba8
    // sibling. This class must never form a Tuple Func -- see the fix note in
    // generate(). Its absence is the structural guarantee; a future edit that
    // wants one has to add it back and will meet this comment first.

    // The colour tables take their element type from the target: 64-bit
    // packed words, or float32 halves of the same bytes where the target has
    // no 64-bit integers (stage4_packed_colour_table_layout.h).
    void configure() {
        ceyx::stage4_colour_table_layout::set_table_element_types(
            get_target(), exp_ramp, tone_curve, encode_gamma,
            huesat_table, huesat_encode, huesat_decode,
            look_table, look_encode, look_decode);
    }

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(1);
        // Tight packing is the frozen contract, not a Halide default we hope
        // holds: asserted on every plane, same as arm B.
        y_plane.dim(0).set_stride(1);
        cb_plane.dim(0).set_stride(1);
        cr_plane.dim(0).set_stride(1);

        Expr width = src.dim(0).extent();
        Expr height = src.dim(1).extent();
        Expr bw = max(black.dim(0).extent(), 1);
        Expr bh = max(black.dim(1).extent(), 1);

        {
            Expr mx = map_repeat_coord(x, width);
            Expr my = map_repeat_coord(y, height);
            Expr level = black(mx % bw, my % bh);
            Expr norm = (cast<float>(src(mx, my)) - level) * inv_range;
            // 32-bit by rule (b), identical to the rgba8 sibling.
            normalized(x, y) = cast<uint32_t>(clamp(norm, 0.0f, 65535.0f));
        }

        auto sample_normalized = [&](Expr sx, Expr sy) {
            return cast<uint16_t>(normalized(sx, sy));
        };
        demosaiced(x, y, c) =
            build_demosaic_expr(x, y, c, sample_normalized, red_x, red_y);

        // THE SEAM, identical to the sibling's: the render reads the demosaic
        // directly, so no Stage-3 intermediate exists on this route either.
        //
        // This calls the EXPR form of the colour body, NOT the
        // Tuple-Func form its rgba8 sibling uses. That is the whole fix, and
        // it is a conformance change rather than a platform guard -- both
        // backends get this identical shape.
        //
        // WHY, in one line: a Tuple Func consumed BY INDEX at five coordinates
        // per output pixel is miscompiled on this project's Vulkan driver.
        // This class shipped that shape for exactly one round and it was wrong
        // on device by up to 137 levels on 12-14% of every plane, while being
        // byte-perfect on Metal -- see the D2 note in ceyx_yuv420_write.h:69-84. The split Stage-4
        // family had already hit this and had already been fixed this way; the
        // fused kernel simply had to conform to the same rule.
        Expr enc_r, enc_g, enc_b;
        ceyx::build_dng_render_stage4_rgb8_exprs(
            x, y,
            [&](Expr sample_x, Expr sample_y, int channel) {
                return demosaiced(sample_x + crop_x, sample_y + crop_y, channel);
            },
            src_w, src_h, src_scale,
            orient_a_x, orient_b_x, orient_c_x,
            orient_a_y, orient_b_y, orient_c_y,
            exp_ramp, tone_curve, encode_gamma, camera_white,
            camera_to_rgb, rgb_to_final,
            huesat_table, huesat_encode, huesat_decode,
            huesat_hue_div, huesat_sat_div, huesat_val_div,
            huesat_has_table, huesat_has_encoding,
            look_table, look_encode, look_decode,
            look_hue_div, look_sat_div, look_val_div,
            look_has_table, look_has_encoding,
            enc_r, enc_g, enc_b);

        // THE CHANNEL IS BORN int32 HERE, NEVER uint8. This is the
        // root-cause fix and it is a PORT, not an invention -- the split
        // Stage-4 family already births int32 at
        // dng_render_stage4_split_expr.h:432-436, and its yuv420 arm is
        // byte-exact against the host-forward control on device while this one
        // was wrong by up to 137 levels.
        //
        // Type rule (a) (304e3abd) forbids birthing a colour channel in an
        // 8/16-bit type on the yuv420 path, and the reason is visible two
        // files away: build_yuv420_planes immediately multiplies this value by
        // coefficients up to 19235. A uint8 birth therefore sits in the middle
        // of wide integer arithmetic, which is the Adreno carry-loss shape this
        // project has already paid for twice. Consumers that need 8-bit BYTES
        // re-narrow at their own store, so the only narrow type on the path is
        // the store itself and it is never an arithmetic operand.
        //
        // WHY THIS CANNOT MOVE AN OUTPUT BYTE: encode8 clamps to
        // [0.0f, 255.0f], so cast<int32_t> and cast<uint8_t> return the same
        // integer for every input. Metal byte-identity is the mechanical check
        // on that claim, not this comment.
        //
        // Three single-value Funcs, NO Tuple anywhere on this path, all three
        // INLINE (never compute_at'd) so no Workgroup array is materialised.
        // This is character-for-character the shape DngRenderStage4SplitYuv420
        // uses -- both the un-Tupling and now the int32 birth.
        Func rgb8_r("rgb8_r"), rgb8_g("rgb8_g"), rgb8_b("rgb8_b");
        rgb8_r(x, y) = cast<int32_t>(enc_r);
        rgb8_g(x, y) = cast<int32_t>(enc_g);
        rgb8_b(x, y) = cast<int32_t>(enc_b);

        // The luma plane's extents ARE the oriented output extents, so the
        // odd-extent edge clamp reads them from there rather than from a
        // separate scalar the host could get wrong.
        ceyx::build_yuv420_planes(x, y, rgb8_r, rgb8_g, rgb8_b,
                                  y_plane.dim(0).extent(),
                                  y_plane.dim(1).extent(),
                                  y_plane, cb_plane, cr_plane);
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var x("x"), y("y");
        // NOTHING beyond the shared plane schedule. In particular `normalized`
        // is left INLINE on every target, unlike the rgba8 sibling which stages
        // it at the CPU dst's row-block: here it feeds THREE outputs (Y, Cb and
        // Cr), so there is no single loop level to compute it at, and a
        // per-plane staging would be three different schedules for one Func.
        // Inline is the only shape that keeps one body for all three planes.
        ceyx::schedule_yuv420_planes(get_target(), guard_tail, x, y, y_plane,
                                     cb_plane, cr_plane);
    }
};

HALIDE_REGISTER_GENERATOR(RawBayerFusedRender, raw_bayer_fused_render)
HALIDE_REGISTER_GENERATOR(RawBayerFusedRenderYuv420,
                          raw_bayer_fused_render_yuv420)
