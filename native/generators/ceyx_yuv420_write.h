#ifndef CEYX_YUV420_WRITE_H
#define CEYX_YUV420_WRITE_H

// The ONE yuv420 plane-write implementation, shared by every Stage-4 arm.
//
// WHY THIS FILE EXISTS
// --------------------
// The campaign ships yuv420 output on two kernel shapes: the fused
// Bayer-demosaic+render kernel (arm A) and the two-stage Stage-4 kernels in
// both backend families (arm B). The plan is explicit that the arms may differ
// in WHERE the RGB comes from and must NOT differ in HOW yuv420 is written --
// a per-arm or per-backend siting/rounding divergence is exactly the defect
// test Y7 exists to catch, and the standing no-divergence user ruling forbids
// it outright. So the plane math lives here once and every arm calls it.
//
// THE ARITHMETIC IS NOT DEFINED HERE. Every constant comes from
// native/include/ceyx_yuv420_oracle.h, which was transcribed from the
// libjpeg-turbo actually vendored on this tree. This file builds the Halide
// expressions from those symbols; it never spells a coefficient. That is the
// point of the oracle: the kernels, the host converter and the tests derive
// from one definition rather than three hand-copied coefficient sets.
//
// THREE THINGS HERE ARE EASY TO GET WRONG AND ARE DELIBERATE
// -----------------------------------------------------------
// 1. Luma and chroma round DIFFERENTLY (kLumaRounding vs kChromaRounding, the
//    latter carrying libjpeg's -1 epsilon). They are separate symbols in the
//    oracle for this reason.
// 2. Chroma is converted PER PIXEL and then box-averaged -- libjpeg runs
//    jccolor before jcsample. Averaging RGB and converting once is a different
//    function, differing by exactly the rounding the fidelity bound measures.
// 3. The 2x2 bias alternates 1,2,1,2 across OUTPUT COLUMNS, restarting each
//    row (oracle chroma_downsample_bias). It is not (a+b+c+d+2)>>2.
//
// ODD EXTENTS: the second source column/row of an edge 2x2 block is clamped to
// the last valid index, which replicates libjpeg's expand_right_edge before
// h2v2_downsample. Plane extents are ceil(w/2) x ceil(h/2) by the frozen
// contract; the caller allocates them, this file only produces the values.
//
// LAYOUT IS NOT DECIDED HERE either: three separate 2-D Funcs are produced and
// the HOST computes the three plane offsets into one contiguous destination
// (shape 1). The kernel decides nothing about layout -- the discipline that
// made the fused-orientation work lower correctly on Vulkan after two
// in-kernel formulations mis-lowered.
//
// COST: the colour body runs ONCE per output pixel, ONE pixel per GPU thread.
// build_yuv420_planes evaluates the body into one Func, the colour pixel (one
// packed uint32 per output pixel), and routes every plane through the 2x2
// colour block that reads it. schedule_yuv420_planes computes the colour
// pixels of one plane tile (32x32 luma pixels) first, one pixel per GPU
// thread in four steps, into a fixed 4 KiB uint32 GPU shared array per
// workgroup, then writes the three planes in one loop nest (compute_with),
// one iteration per chroma sample: the Y plane's four samples and the Cb and
// Cr box averages read the same four colour pixels. No frame-sized buffer.
// History, measured on Mali-G925 (fused X-Trans kernel, RGBA8 = 110-130 ms):
// one kernel per plane re-evaluated the body 3x per pixel (597 ms); one
// kernel evaluating the body for the whole 2x2 block per thread ran it once
// per pixel but at a quarter of the threads, four bodies live per thread
// (222-231 ms; Bayer 130-135 ms vs 45 ms RGBA8). A frame-wide colour pass
// (4 B/px device buffer) measured 112-124 ms but added ~100 MiB peak device
// memory per decode; this per-tile pass measured 138-139 ms X-Trans, 39-43 ms
// Bayer, with no extra memory (lead ruling: the per-tile version).

#include "Halide.h"

#include "ceyx_yuv420_oracle.h"

namespace ceyx {

#ifdef CEYX_DBGVK_WIDE32
// Scratch-probe marker. Arbitrary, but must be a value the real luma
// arithmetic cannot produce, so a degenerate plane is distinguishable from a
// real one. Not present in any shipping build.
inline constexpr int32_t kDbgWideMarker = 0x5A5A5A;
#endif

// `rgb8_r` / `rgb8_g` / `rgb8_b` are THREE SEPARATE single-value Funcs over
// (x, y), each producing the display-referred R, G or B at OUTPUT coordinate
// (x, y), orientation already applied.
//
// WHY THREE FUNCS AND NOT ONE 3-TUPLE FUNC (2026-09-20, D2 root cause)
// ---------------------------------------------------------------------
// This took a 3-Tuple Func until the tier-1 on-device Vulkan run. The split
// Stage-4 family exists precisely to avoid Vulkan Tuple codegen
// (halide_aot.cmake:86-92), and its rgba8 sibling never forms a Tuple -- but
// the split yuv420 class wrapped its three channel Exprs in a Tuple Func
// purely to match this signature, then this file consumed it by tuple index at
// FIVE coordinates per output pixel. On device that produced planes
// disagreeing with the same device's own rgba8 on 12-33% of pixels, with a
// bimodal error histogram (a one-sided +1 population and a gross population
// separated by a hard gap at d=3..8) -- not the shape float-strictness noise
// makes. Taking the channels un-Tupled conforms the yuv420 classes to the
// split family's own documented design rule. It is NOT a platform guard: both
// families pass three Funcs through this one signature, so the arms still
// cannot diverge in HOW yuv420 is written, which is the whole point of the
// file.
//
// luma_width / luma_height are the FULL ORIENTED output extents, used only to
// clamp the odd-extent edge block. tile_x0 / tile_y0 are the absolute luma
// origin of the planes being written (both even; 0, 0 for a whole frame): the
// planes are indexed from 0 (schedule_yuv420_planes) and plane pixel (x, y) is
// output pixel (x + tile_x0, y + tile_y0), so a host segment writes one tile of
// each plane through min-0 crops.
// PlaneOut is templated only because a generator's `Output<Buffer<uint8_t>>` is
// not a `Halide::Func` and does not convert to one; it is definable with
// operator() exactly like a Func, which is all this function needs. One body,
// every caller.
//
// THE COLOUR PIXEL AND THE COLOUR BLOCK. colour_pixel(x, y) is the colour of
// output pixel (x, y). R, G and B are packed into ONE uint32 (r | g<<8 | b<<16,
// each in [0,255] -- the bound the luma proof below already relies on)
// because Halide CSE is per stored expression: three per-channel Funcs would
// each re-run the shared demosaic+colour body. block(column, row, x, y) is
// colour_pixel(min(2x+column, w-1), min(2y+row, h-1)) for column, row in
// {0, 1}: the 2x2 footprint of chroma sample (x, y), with the odd-extent edge
// clamp applied once here. 32 bits throughout: a per-thread array below 32 bits
// is the Vulkan miscompile recorded at schedule_yuv420_planes. The generator
// stores the returned block and hands it to schedule_yuv420_planes; a
// generator that stages a producer of the colour body (the split scaled box
// cell sum) computes it at colour_pixel's GPU thread loop
// (kColourPixelThreadLoop), one output pixel per evaluation.
inline const char *const kColourPixelThreadLoop = "xi";

struct Yuv420ColourBlock {
    Halide::Func colour_pixel{"yuv420_colour_pixel"};
    Halide::Func packed_rgb{"yuv420_colour_block"};
    // The block entries unpacked ONCE (channel 0 = R, 1 = G, 2 = B, each an
    // int32 in [0,255]); luma, Cb and Cr all read this, none re-unpacks.
    Halide::Func channels{"yuv420_colour_block_channels"};
    Halide::Var column{"block_column"};
    Halide::Var row{"block_row"};
    Halide::Var channel_index{"block_channel"};
};

template <typename PlaneOut>
Yuv420ColourBlock build_yuv420_planes(Halide::Var x, Halide::Var y,
                                      Halide::Func rgb8_r,
                                      Halide::Func rgb8_g,
                                      Halide::Func rgb8_b,
                                      Halide::Expr luma_width,
                                      Halide::Expr luma_height,
                                      Halide::Expr tile_x0,
                                      Halide::Expr tile_y0,
                                      PlaneOut &y_plane,
                                      PlaneOut &cb_plane,
                                      PlaneOut &cr_plane) {
    using namespace Halide;
    namespace o = ceyx::yuv420;

    Yuv420ColourBlock block;
    // colour_pixel is indexed in the tile's LOCAL coordinates; the clamp is
    // the full-frame edge expressed locally (tile origin even, so the luma
    // parity and chroma pairing match the absolute frame's).
    Expr ax = x + tile_x0;
    Expr ay = y + tile_y0;
    // Packed UNSIGNED: the fields are non-negative 24-bit values, so the unpack
    // below is a plain shift and mask instead of a signed division by 2^k plus
    // a floor fix-up. 32-bit, so still clear of the sub-32-bit Workgroup
    // miscompile.
    block.colour_pixel(x, y) = cast<uint32_t>(rgb8_r(ax, ay)) |
                               (cast<uint32_t>(rgb8_g(ax, ay)) << 8) |
                               (cast<uint32_t>(rgb8_b(ax, ay)) << 16);
    {
        Expr sx = min(2 * x + block.column, luma_width - tile_x0 - 1);
        Expr sy = min(2 * y + block.row, luma_height - tile_y0 - 1);
        block.packed_rgb(block.column, block.row, x, y) =
            block.colour_pixel(sx, sy);
    }

    // Unsigned shift and mask, then ONE cast to the int32 the plane
    // arithmetic below runs in (that arithmetic stays signed: the luma
    // comment's do-not-retry list covers it). Each block entry is unpacked
    // here once; luma, Cb and Cr read the unpacked channels.
    block.channels(block.column, block.row, x, y, block.channel_index) =
        cast<int32_t>((block.packed_rgb(block.column, block.row, x, y) >>
                       cast<uint32_t>(8 * block.channel_index)) &
                      Expr(uint32_t(0xFF)));

    // `index` is a C++ int, resolved at generator time -- this selects one of
    // three channels, it does not emit a select() into the pipeline.
    // (column, row, chroma_x, chroma_y) addresses the colour block; see above.
    auto channel = [&](Expr column, Expr row, Expr chroma_x, Expr chroma_y,
                       int index) {
        return block.channels(column, row, chroma_x, chroma_y, index);
    };

    // --- luma, one sample per output pixel ---------------------------------
    {
        Expr column = x % 2, row = y % 2, chroma_x = x / 2, chroma_y = y / 2;
        Expr r = channel(column, row, chroma_x, chroma_y, 0);
        Expr g = channel(column, row, chroma_x, chroma_y, 1);
        Expr b = channel(column, row, chroma_x, chroma_y, 2);

        // THE LUMA DOT PRODUCT IS SUMMED IN SPLIT HIGH/LOW HALVES. This is
        // ADOPTED ON MEASUREMENT ALONE (2026-09-20): on device it eliminates
        // the "+1" error population that four rounds of downstream fixes could
        // not touch. THE MECHANISM IS NOT ESTABLISHED. Do not add one to this
        // comment without device evidence.
        //
        // Not a precision choice and not a platform guard: both arms and both
        // backends get this identical body, so the arms cannot diverge in HOW
        // yuv420 is written.
        //
        // THE EVIDENCE, and all that is claimed. Two builds differing ONLY in
        // this expression, same shipping configuration, same device, md5 of the
        // device pair verified both directions, V-checks on record:
        //   Y |kernel-control| == 1 population, per route
        //     HEAD form   3110547 / 11198070 / 15429072   (dbg-vf-24, verdict
        //                                                  dbg-vf-25)
        //     this form        32 /        0 /        0   (dbg-vf-17, verdict
        //                                                  dbg-vf-18)
        //     routes in order: bayer-arw, xtrans-raf, linearrgb-x3f.
        // The residual 32 on bayer-arw is TWO-SIDED (15 above, 17 below) and
        // bayer-arw alone takes its control from the FUSED kernel, whose 1-LSB
        // cross-kernel residue is a closed non-defect. The "+1" defect was
        // strictly one-sided. If bayer's residual is ever shown one-sided or
        // growing, that attribution is falsified and this reopens.
        //
        // WHAT THIS DOES NOT FIX. A SECOND, INDEPENDENT defect remains and is
        // tracked separately: a gross (>=9) error population, invariant under
        // the luma expression -- the mid-gross bucket is bit-identical, count
        // for count, between the two builds above (1187898 / 6483171 / 1149874
        // in BOTH), so it is not produced by this arithmetic. Byte-exactness of
        // the Y plane against the host control is therefore still RED on
        // Vulkan, for a reason that is not this expression. Metal is exact.
        //
        // WHY EARLIER ATTEMPTS FAILED, as a do-not-retry list -- each refuted on
        // its own device evidence, each with the identical affected population:
        // clamping or casting before the store (dbg-vk2-13, t12d5-09-verdicts;
        // the value is already wrong upstream of both), unsigned shift
        // (dbg-vk2-44), int64 accumulation (dbg-vk2-94, the widening provably
        // in the SPIR-V), fp32 evaluation (t12e2-27, the float constants
        // provably in the SPIR-V).
        //
        // A PREVIOUS VERSION OF THIS COMMENT ARGUED that the split works
        // because no intermediate it forms reaches 2^23. THAT ARGUMENT IS
        // FALSIFIED, and it is recorded here so it is not re-derived: this same
        // split was measured pre-cast through the wide32 instrument and was
        // REFUTED there (t12e2-38), and chroma's coefficients produce
        // intermediates above 2^23 while chroma is byte-perfect. Staying under
        // 2^23 is neither necessary nor sufficient.
        //
        // The identity below is nonetheless exact, which is why adopting it is
        // safe regardless of mechanism: with ti = 65536*hi + li, 0 <= li <
        // 65536 (every ti is non-negative, so >> and & are exactly quotient and
        // remainder), and 2*tg = 38470*g,
        //     S = tr + 2*tg + tb + 32768 = 65536*H + L,  L >= 0
        // hence floor(S/65536) = H + (L >> 16), which is what the oracle
        // computes, for every input. Bounds: tr <= 4996725, tg <= 4904925,
        // tb <= 1905105, L <= 294908, H <= 253, result <= 255 -- so the
        // unclamped uint8 store below cannot overflow. That the simplifier
        // does not refold the split back into a single dot product was
        // verified once by inspecting the generated IR (%int_19235 present /
        // 38470 absent, re-confirmed for the shipping build) -- no standing
        // test checks it.
        static_assert(o::kGToY % 2 == 0,
                      "the split below halves kGToY exactly; an odd "
                      "coefficient voids the exactness proof");
        Expr tr = Expr(o::kRToY) * r;
        Expr tg = Expr(o::kGToY / 2) * g;
        Expr tb = Expr(o::kBToY) * b;
        Expr scale_mask = Expr((1 << o::kScaleBits) - 1);
        Expr luma_hi = (tr >> o::kScaleBits) + 2 * (tg >> o::kScaleBits) +
                       (tb >> o::kScaleBits);
        Expr luma_lo = (tr & scale_mask) + 2 * (tg & scale_mask) +
                       (tb & scale_mask) + Expr(o::kLumaRounding);
        Expr luma_scaled = luma_hi + (luma_lo >> o::kScaleBits);

#ifdef CEYX_DBGVK_WIDE32
        // DBG-VK2 SCRATCH PROBE. Compile-time inert: no build configuration
        // defines CEYX_DBGVK_WIDE32, and it is retained deliberately because it
        // is the only instrument that can read this kernel's pre-cast value --
        // the uint8 store destroys it -- and the defect-#2 investigation is
        // still open.
        // Row 0 carries a fixed marker so a degenerate all-zero plane cannot be
        // mistaken for a clean result.
        //
        // CEYX_DBGVK_INTFORM re-publishes the OLD integer form through this
        // same instrument. It is the negative control: on device it must still
        // read S - 2^24 for S >= 2^23. Without it, "the float form reads
        // clean" cannot be distinguished from "I changed the instrument and it
        // stopped being able to see the defect".
#ifdef CEYX_DBGVK_INTFORM
        Expr dbg_val = cast<int32_t>(
            (o::kRToY * r + o::kGToY * g + o::kBToY * b + o::kLumaRounding) >>
            o::kScaleBits);
#else
        Expr dbg_val = cast<int32_t>(luma_scaled);
#endif
        y_plane(x, y) = select(y == 0, Expr(kDbgWideMarker), dbg_val);
#else
        // No clamp: luma_scaled is provably in [0,255] (see the bounds above),
        // and a clamp here is a refuted route (dbg-vk2-13, t12d5-09-verdicts).
        // This is HEAD's store idiom (t12e-01-head-write-h.txt:115-117).
        y_plane(x, y) = cast<uint8_t>(luma_scaled);
#endif
    }

    // --- chroma: convert per pixel, then box-average the 2x2 ---------------
    // Same four colour-block entries for Cb and Cr (the edge clamp is inside
    // the block), and the same bias, so a divergence between the two planes
    // is impossible by construction.
    Expr bias = 1 + (x % 2);  // oracle chroma_downsample_bias, as an Expr

    auto chroma_sample = [&](int column, int row, int32_t r_coeff,
                             int32_t g_coeff, int32_t b_coeff) {
        // Cast to uint8 FIRST, exactly as libjpeg does: jccolor writes 8-bit
        // samples and jcsample averages those, not the wider intermediates.
        return cast<int32_t>(cast<uint8_t>(
            (r_coeff * channel(column, row, x, y, 0) +
             g_coeff * channel(column, row, x, y, 1) +
             b_coeff * channel(column, row, x, y, 2) + o::kChromaRounding) >>
            o::kScaleBits));
    };

    auto box = [&](int32_t r_coeff, int32_t g_coeff, int32_t b_coeff) {
        return cast<uint8_t>(
            (chroma_sample(0, 0, r_coeff, g_coeff, b_coeff) +
             chroma_sample(1, 0, r_coeff, g_coeff, b_coeff) +
             chroma_sample(0, 1, r_coeff, g_coeff, b_coeff) +
             chroma_sample(1, 1, r_coeff, g_coeff, b_coeff) + bias) >>
            2);
    };

#ifdef CEYX_DBGVK_WIDE32
    (void)box;
    cb_plane(x, y) = Expr(kDbgWideMarker);
    cr_plane(x, y) = Expr(kDbgWideMarker);
#else
    cb_plane(x, y) = box(o::kRToCb, o::kGToCb, o::kBToCb);
    cr_plane(x, y) = box(o::kRToCr, o::kGToCr, o::kBToCr);
#endif
    return block;
}

// The ONE schedule for a yuv420 plane triple, used by every yuv420 generator
// (fused Bayer / X-Trans / linear-RGB and the four Stage-4 yuv420 classes), so
// no family, arm or backend can drift into its own scheduling.
//
// ONE LOOP NEST FOR ALL THREE PLANES: one iteration per CHROMA sample. The
// luma plane is split 2x2 (both halves unrolled, GuardWithIf for odd
// extents), so its outer loops have the chroma extents ceil(w/2) x ceil(h/2);
// all three planes are then tiled identically (16x16, GPU blocks/threads or
// CPU tiles with parallel tile rows) and Cb and Cr are fused into the luma
// nest at the innermost tile loop (compute_with). The colour block is
// computed there: four colour-pixel loads per iteration, feeding four Y
// samples, one Cb and one Cr. The colour pixel itself is computed before the
// plane nest, one pixel per GPU thread (see COST at the top of this file).
//
// The colour block is a fixed 2x2x1x1 uint32 per-thread array whose every index
// is a constant (the block loops and the luma halves are unrolled), so it
// never becomes a Workgroup array (miscompiled below 32 bits on the Vulkan
// driver this project targets) and never has a data-dependent index (wrong on
// lavapipe while Metal was exact, see the split scaled cell sum).
//
// Templated on the output type only because the generators' Output<> types are
// distinct C++ types; the body is identical for all callers and contains no
// backend branch beyond has_gpu_feature(), which is the same branch every
// Stage-4-class generator already makes.
template <typename OutputT>
void schedule_yuv420_planes(const Halide::Target &t, bool guard_tail,
                            Halide::Var x, Halide::Var y,
                            const Yuv420ColourBlock &block, OutputT &y_plane,
                            OutputT &cb_plane, OutputT &cr_plane) {
    using namespace Halide;
    constexpr int kTileExtent = 16;
    Var x_pair("x_pair"), y_pair("y_pair"), x_half("x_half"), y_half("y_half");
    Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
    const TailStrategy tile_tail =
        guard_tail ? TailStrategy::GuardWithIf : TailStrategy::Auto;

    // The frozen plane contract (raw_ffi_api.h: origin 0, chroma extents
    // ceil(w/2) x ceil(h/2), exactly what every host binding passes) stated to
    // Halide, so the three loop nests provably have the same bounds and fuse
    // without per-plane guards. A host segment passes min-0 crops of one tile
    // and the tile origin as build_yuv420_planes' tile_x0/tile_y0.
    // The luma min stays 0: leaving it free (chroma min = luma min / 2) fails
    // to compile for dng_render_stage4_scaled_preavg_yuv420 with "Symbol not
    // found: y_plane.s0.x.x_pair.fused.xo.block_id_x.loop_extent" (Halide v21).
    for (int dim = 0; dim < 2; ++dim) {
        Expr chroma_extent = (y_plane.dim(dim).extent() + 1) / 2;
        y_plane.dim(dim).set_min(0);
        cb_plane.dim(dim).set_min(0).set_extent(chroma_extent);
        cr_plane.dim(dim).set_min(0).set_extent(chroma_extent);
    }

    y_plane.split(x, x_pair, x_half, 2, TailStrategy::GuardWithIf)
        .split(y, y_pair, y_half, 2, TailStrategy::GuardWithIf)
        .reorder(x_half, y_half, x_pair, y_pair)
        .unroll(x_half)
        .unroll(y_half);

    auto tile = [&](OutputT &plane, Var column, Var row) {
        if (t.has_gpu_feature()) {
            plane.gpu_tile(column, row, xo, yo, xi, yi, kTileExtent,
                           kTileExtent, tile_tail);
        } else {
            plane.tile(column, row, xo, yo, xi, yi, kTileExtent, kTileExtent,
                       tile_tail)
                .parallel(yo);
        }
    };
    // compute_with matches loop NAMES, which carry the split chain
    // (y_plane.s0.x.x_pair.xi): give each chroma plane the same chain with a
    // trivial unit split, which Halide lowers to no loop at all.
    for (OutputT *chroma : {&cb_plane, &cr_plane}) {
        chroma->split(x, x_pair, x_half, 1)
            .split(y, y_pair, y_half, 1)
            .reorder(x_half, y_half, x_pair, y_pair);
    }
    tile(y_plane, x_pair, y_pair);
    tile(cb_plane, x_pair, y_pair);
    tile(cr_plane, x_pair, y_pair);

    // Output<> converts to Func, not to Stage; the luma Func is the parent of
    // the fused group, so the block is computed at ITS loop level.
    Func luma = y_plane;
    cb_plane.compute_with(luma, xi);
    cr_plane.compute_with(luma, xi);

    // The colour pass, per plane tile: its 32x32 colour pixels (the 2x2
    // footprint of the tile's 16x16 chroma samples, edge clamp included) in a
    // constant-size uint32 GPU shared array, one output pixel per GPU thread
    // per step. 32 bits keep it clear of the sub-32-bit Workgroup miscompile.
    // CPU targets compute the same tile region, vectorized.
    Func colour_pixel = block.colour_pixel;
    if (t.has_gpu_feature()) {
        Var pixel_xo("xo"), pixel_yo("yo"), pixel_xi(kColourPixelThreadLoop),
            pixel_yi("yi");
        colour_pixel.compute_at(luma, xo)
            .bound_storage(x, 2 * kTileExtent)
            .bound_storage(y, 2 * kTileExtent)
            .tile(x, y, pixel_xo, pixel_yo, pixel_xi, pixel_yi, kTileExtent,
                  kTileExtent, TailStrategy::GuardWithIf)
            .gpu_threads(pixel_xi, pixel_yi);
    } else {
        colour_pixel.compute_at(luma, xo).vectorize(x, 8);
    }

    // The colour block holds the four colour pixels one plane iteration
    // reads, loaded once for all three planes.
    Func packed_rgb = block.packed_rgb;
    packed_rgb.compute_at(luma, xi)
        .bound(block.column, 0, 2)
        .bound(block.row, 0, 2)
        .bound_extent(x, 1)
        .bound_extent(y, 1)
        .unroll(block.column)
        .unroll(block.row);

    Func channels = block.channels;
    channels.compute_at(luma, xi)
        .bound(block.column, 0, 2)
        .bound(block.row, 0, 2)
        .bound(block.channel_index, 0, 3)
        .bound_extent(x, 1)
        .bound_extent(y, 1)
        .unroll(block.column)
        .unroll(block.row)
        .unroll(block.channel_index);
}

}  // namespace ceyx

#endif  // CEYX_YUV420_WRITE_H
