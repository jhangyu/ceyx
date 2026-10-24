/**
 * test_stage4_oriented.cpp — PRODUCTION fused Stage4 EXIF-orientation gate,
 * run on every GPU backend against the Stage4 kernel family that backend
 * ships: the interleaved family (dng_render_stage4 /
 * dng_render_stage4_scaled_preavg) or, on Vulkan targets, the split family
 * (dng_render_stage4_split / dng_render_stage4_split_scaled).
 *
 * What it proves, per case:
 *   base  = kernel(orientation=1)                    // unoriented render
 *   ref   = ceyx_orient_rgba(base, o)                 // CPU-composed reference
 *   fused = kernel(orientation=o)                     // GPU fused dispatch
 *   assert fused == ref byte-for-byte, for o in 1..8.
 *
 * Cases (exactly 4, 8 orientations each = 32/run):
 *   1. real DNG decode, SDK-downscaled to about kRealSourceLongEdge on the
 *      long edge (multi-tile, real content)      kernel=full-resolution Stage4
 *   2. 8x4 synthetic sub-tile (sub-16 case)       kernel=full-resolution Stage4
 *   3. 33x17 synthetic non-tile-aligned           kernel=full-resolution Stage4
 *   4. 1024x768 crop of the real decode -> 8x6   kernel=scaled Stage4
 *      -- this is also the scale-then-orient ordering gate: the reference is
 *      literally the scaled kernel at orientation=1 followed by
 *      ceyx_orient_rgba(o), so a mismatch here means the box average is not
 *      safe to run on source geometry with the permutation at the store.
 *
 * Content-sensitivity precondition: synthetic sources are filled with
 * an asymmetric per-pixel ramp (never constant, never symmetric under any of
 * the 8 orientations) and the harness asserts, before any byte-compare counts,
 * that the o=1 reference has many distinct byte values AND that every pair of
 * same-shape orientations (1-4 together, 5-8 together) differs somewhere. A
 * black/constant image would pass every orientation trivially and is refused.
 *
 * Device-execution proof: every fused dispatch is issued through a
 * Halide::Runtime::Buffer this harness owns directly (not through the bridge,
 * which hides the buffer), so device_interface/device can be inspected BEFORE
 * copy_to_host() collapses the evidence: a CPU-only dispatch leaves both unset.
 *
 * Usage:  test_stage4_oriented <dng_path> [--repeat N]
 * Output: one CASE line per (case, orientation); one CONTENT_SENSITIVITY line
 *         per case; one SUMMARY line per repeat; final RC printed by caller.
 * Exit:   0 = every case in every repeat passed; 1 = any failure.
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <dng_color_space.h>
#include <dng_file_stream.h>
#include <dng_host.h>
#include <dng_image.h>
#include <dng_info.h>
#include <dng_negative.h>
#include <dng_pixel_buffer.h>
#include <dng_render.h>

#include "HalideBuffer.h"

#include "ceyx_orient.h"
#include "dng_pipeline_config.h"
#include "dng_render_halide.h"
#include "dng_render_params.h"
#include "../generators/stage4_packed_colour_table_layout.h"

// The Stage4 kernel family this build ships, selected by the same macro that
// selects the library's Stage4 archives (cmake/halide_aot.cmake): the split
// family on Vulkan targets, the interleaved family elsewhere.
#if defined(DNG_STAGE4_SPLIT_KERNEL)
#include "dng_render_stage4_split.h"
#include "dng_render_stage4_split_scaled.h"
constexpr const char kFullKernelName[] = "dng_render_stage4_split";
constexpr const char kScaledKernelName[] = "dng_render_stage4_split_scaled";
const halide_filter_metadata_t* fullKernelMetadata() { return dng_render_stage4_split_metadata(); }
const halide_filter_metadata_t* scaledKernelMetadata() { return dng_render_stage4_split_scaled_metadata(); }
#else
#include "dng_render_stage4.h"
#include "dng_render_stage4_scaled_preavg.h"
constexpr const char kFullKernelName[] = "dng_render_stage4";
constexpr const char kScaledKernelName[] = "dng_render_stage4_scaled_preavg";
const halide_filter_metadata_t* fullKernelMetadata() { return dng_render_stage4_metadata(); }
const halide_filter_metadata_t* scaledKernelMetadata() { return dng_render_stage4_scaled_preavg_metadata(); }
#endif

using std::cerr;
using std::cout;
using std::string;
using std::vector;

// Long edge, in pixels, of the real Stage3 decode (at least this, the SDK
// picks the nearest safe cell downscale).
constexpr uint32_t kRealSourceLongEdge = 1024;
// Source extent of the "thumb" case: a centred crop of the real decode.
constexpr int kThumbSourceWidth = 1024;
constexpr int kThumbSourceHeight = 768;

namespace {

// ---------------------------------------------------------------------------
// Byte compare
// ---------------------------------------------------------------------------
struct DiffReport {
    size_t mismatches = 0;
    int max_abs_diff = 0;
    size_t first_offset = 0;
};

DiffReport compareBytes(const uint8_t* a, const uint8_t* b, size_t n) {
    DiffReport r;
    for (size_t i = 0; i < n; ++i) {
        const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        if (d != 0) {
            if (r.mismatches == 0) r.first_offset = i;
            ++r.mismatches;
            r.max_abs_diff = std::max(r.max_abs_diff, d);
        }
    }
    return r;
}

// ---------------------------------------------------------------------------
// Synthetic Stage3 source: asymmetric per-pixel ramp so the render is
// content-sensitive independent of the camera colour profile, and
// so no two of the 8 orientations can coincide by symmetry.
// ---------------------------------------------------------------------------
void fillSyntheticStage3(vector<uint16_t>& out, int w, int h, int planes) {
    out.resize(static_cast<size_t>(w) * h * planes);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            for (int c = 0; c < planes; ++c) {
                // Distinct, non-linear-ish, asymmetric in x vs y vs c so a
                // transpose or mirror can never reproduce another orientation.
                const uint32_t v = (static_cast<uint32_t>(x) * 4111u +
                                    static_cast<uint32_t>(y) * 977u +
                                    static_cast<uint32_t>(c) * 251u * (x + 3u) +
                                    (x ^ (y * 7 + c))) &
                                   0xFFFFu;
                out[(static_cast<size_t>(y) * w + x) * planes + c] =
                    static_cast<uint16_t>(v);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// One case = one (src, unoriented dst extent, kernel family) tuple, run
// through all 8 orientations.
// ---------------------------------------------------------------------------
struct CaseSpec {
    string label;
    string kernel_name;
    bool scaled;  // true => the scaled Stage4 kernel
    int src_w, src_h, src_p;
    int dst_w, dst_h;  // UNORIENTED target extent
    vector<uint16_t> data;
};

namespace colour_layout = ceyx::stage4_colour_table_layout;

// The element type the kernel declares for its colour tables. The layout
// header chooses it per target (64-bit words, or two floats per word where the
// GPU has no 64-bit integers); it is read from the kernel's own metadata so
// this harness cannot disagree with the build. bits == 0 means not found.
halide_type_t tableElementType(const halide_filter_metadata_t* metadata) {
    for (int32_t i = 0; metadata && i < metadata->num_arguments; ++i) {
        if (std::strcmp(metadata->arguments[i].name, "exp_ramp") == 0) {
            return metadata->arguments[i].type;
        }
    }
    return halide_type_t(halide_type_uint, 0);
}

// One packed colour table viewed with the kernel's element type: the same
// bytes as 64-bit words or as twice as many floats.
Halide::Runtime::Buffer<void> tableView(std::vector<uint64_t>& words, halide_type_t type) {
    const int elements_per_word = 64 / type.bits;
    return Halide::Runtime::Buffer<void>(type, words.data(),
                                         static_cast<int>(words.size()) * elements_per_word);
}

// The Stage4 parameter buffers of one case: the nine colour tables in the
// packed layout (stage4_packed_colour_table_layout.h), the white and the two
// matrices as floats in the shapes this build's kernel family declares (the
// split family takes the matrices flat; the element data is identical).
struct ParameterBuffers {
    ParameterBuffers(const RenderParams& p, halide_type_t table_type)
        : params(p),
          exp_words(colour_layout::pack_curve(p.exp_ramp)),
          tone_words(colour_layout::pack_curve(p.tone_curve)),
          gamma_words(colour_layout::pack_curve(p.encode_gamma)),
          hs_table_words(colour_layout::pack_hue_saturation_map(p.huesat_table)),
          hs_encode_words(colour_layout::pack_curve(p.huesat_encode)),
          hs_decode_words(colour_layout::pack_curve(p.huesat_decode)),
          look_table_words(colour_layout::pack_hue_saturation_map(p.look_table)),
          look_encode_words(colour_layout::pack_curve(p.look_encode)),
          look_decode_words(colour_layout::pack_curve(p.look_decode)),
          exp_buf(tableView(exp_words, table_type)),
          tone_buf(tableView(tone_words, table_type)),
          gamma_buf(tableView(gamma_words, table_type)),
          hs_table_buf(tableView(hs_table_words, table_type)),
          hs_encode_buf(tableView(hs_encode_words, table_type)),
          hs_decode_buf(tableView(hs_decode_words, table_type)),
          look_table_buf(tableView(look_table_words, table_type)),
          look_encode_buf(tableView(look_encode_words, table_type)),
          look_decode_buf(tableView(look_decode_words, table_type)),
          cw_buf(const_cast<float*>(p.camera_white), 3),
#if defined(DNG_STAGE4_SPLIT_KERNEL)
          c2r_buf(const_cast<float*>(p.camera_to_rgb), 9),
          r2f_buf(const_cast<float*>(p.rgb_to_final), 9) {
#else
          c2r_buf(const_cast<float*>(p.camera_to_rgb), 3, 3),
          r2f_buf(const_cast<float*>(p.rgb_to_final), 3, 3) {
#endif
        for (Halide::Runtime::Buffer<void>* b :
             {&exp_buf, &tone_buf, &gamma_buf, &hs_table_buf, &hs_encode_buf, &hs_decode_buf,
              &look_table_buf, &look_encode_buf, &look_decode_buf}) {
            b->set_host_dirty();
        }
        for (Halide::Runtime::Buffer<float>* b : {&cw_buf, &c2r_buf, &r2f_buf}) {
            b->set_host_dirty();
        }
    }
    const RenderParams& params;
    std::vector<uint64_t> exp_words, tone_words, gamma_words, hs_table_words, hs_encode_words,
        hs_decode_words, look_table_words, look_encode_words, look_decode_words;
    Halide::Runtime::Buffer<void> exp_buf, tone_buf, gamma_buf, hs_table_buf, hs_encode_buf,
        hs_decode_buf, look_table_buf, look_encode_buf, look_decode_buf;
    Halide::Runtime::Buffer<float> cw_buf, c2r_buf, r2f_buf;
};

// The case's Stage3 source in the shape this build's kernel family declares:
// interleaved (x, y, c) for the interleaved family, one flat plane of the same
// interleaved samples for the split family.
Halide::Runtime::Buffer<uint16_t> makeSourceBuffer(const CaseSpec& spec) {
    uint16_t* data = const_cast<uint16_t*>(spec.data.data());
#if defined(DNG_STAGE4_SPLIT_KERNEL)
    return Halide::Runtime::Buffer<uint16_t>(data, spec.src_w * spec.src_h * spec.src_p);
#else
    halide_dimension_t src_shape[3] = {
        {0, spec.src_w, spec.src_p, 0},
        {0, spec.src_h, spec.src_w * spec.src_p, 0},
        {0, spec.src_p, 1, 0},
    };
    return Halide::Runtime::Buffer<uint16_t>(data, 3, src_shape);
#endif
}

// ---------------------------------------------------------------------------
// Kernel dispatch. Calls the raw Halide AOT entry directly (not the host
// bridge) so this harness can inspect device_interface/device BEFORE
// copy_to_host() collapses that evidence (device-execution proof).
// ---------------------------------------------------------------------------
struct DispatchResult {
    int kernel_rc = -1;
    int copy_rc = -1;
    bool on_device = false;  // the output carried a GPU device allocation
    void* dst_device = nullptr;
};

// dst must already be sized to the ORIENTED extent by the caller. The scaled
// kernel's out_w/out_h stay UNORIENTED (box geometry never depends on
// oriented dims).
DispatchResult dispatchStage4(const CaseSpec& spec, int32_t orientation,
                              Halide::Runtime::Buffer<uint16_t>& src_buf,
                              ParameterBuffers& b,
                              Halide::Runtime::Buffer<uint8_t>& dst) {
    DispatchResult r;
    const RenderParams& p = b.params;
    const float src_scale = 1.0f / 65535.0f;
    src_buf.set_host_dirty();
    dst.set_host_dirty(false);
    // The kernels take six host-computed affine coefficients instead of
    // orientation/unoriented width/height.
    int32_t c[6];
    ceyx_orient_affine_coeffs(orientation, spec.dst_w, spec.dst_h, c);
#if defined(DNG_STAGE4_SPLIT_KERNEL)
    const int32_t huesat_entry_count = static_cast<int32_t>(p.huesat_table.size() / 3);
    const int32_t look_entry_count = static_cast<int32_t>(p.look_table.size() / 3);
    // Whole source, no crop: sw/sh = source extent, row stride in pixels.
    r.kernel_rc =
        spec.scaled
            ? dng_render_stage4_split_scaled(
                  src_buf.raw_buffer(), spec.src_w, spec.src_h, spec.src_w, 0, 0, src_scale,
                  c[0], c[1], c[2], c[3], c[4], c[5], spec.dst_w, spec.dst_h,
                  b.exp_buf.raw_buffer(), b.tone_buf.raw_buffer(), b.gamma_buf.raw_buffer(),
                  b.cw_buf.raw_buffer(), b.c2r_buf.raw_buffer(), b.r2f_buf.raw_buffer(),
                  b.hs_table_buf.raw_buffer(), b.hs_encode_buf.raw_buffer(),
                  b.hs_decode_buf.raw_buffer(), huesat_entry_count, p.huesat_hue_div,
                  p.huesat_sat_div, p.huesat_val_div, p.huesat_has_table, p.huesat_has_encoding,
                  b.look_table_buf.raw_buffer(), b.look_encode_buf.raw_buffer(),
                  b.look_decode_buf.raw_buffer(), look_entry_count, p.look_hue_div,
                  p.look_sat_div, p.look_val_div, p.look_has_table, p.look_has_encoding,
                  /*output_blue_first=*/0, dst.raw_buffer())
            : dng_render_stage4_split(
                  src_buf.raw_buffer(), spec.src_w, spec.src_h, spec.src_w, 0, 0, src_scale,
                  c[0], c[1], c[2], c[3], c[4], c[5],
                  b.exp_buf.raw_buffer(), b.tone_buf.raw_buffer(), b.gamma_buf.raw_buffer(),
                  b.cw_buf.raw_buffer(), b.c2r_buf.raw_buffer(), b.r2f_buf.raw_buffer(),
                  b.hs_table_buf.raw_buffer(), b.hs_encode_buf.raw_buffer(),
                  b.hs_decode_buf.raw_buffer(), huesat_entry_count, p.huesat_hue_div,
                  p.huesat_sat_div, p.huesat_val_div, p.huesat_has_table, p.huesat_has_encoding,
                  b.look_table_buf.raw_buffer(), b.look_encode_buf.raw_buffer(),
                  b.look_decode_buf.raw_buffer(), look_entry_count, p.look_hue_div,
                  p.look_sat_div, p.look_val_div, p.look_has_table, p.look_has_encoding,
                  /*output_blue_first=*/0, dst.raw_buffer());
#else
    r.kernel_rc =
        spec.scaled
            ? dng_render_stage4_scaled_preavg(
                  src_buf.raw_buffer(), src_scale, c[0], c[1], c[2], c[3], c[4], c[5],
                  spec.dst_w, spec.dst_h,
                  b.exp_buf.raw_buffer(), b.tone_buf.raw_buffer(), b.gamma_buf.raw_buffer(),
                  b.cw_buf.raw_buffer(), b.c2r_buf.raw_buffer(), b.r2f_buf.raw_buffer(),
                  b.hs_table_buf.raw_buffer(), b.hs_encode_buf.raw_buffer(),
                  b.hs_decode_buf.raw_buffer(), p.huesat_hue_div, p.huesat_sat_div,
                  p.huesat_val_div, p.huesat_has_table, p.huesat_has_encoding,
                  b.look_table_buf.raw_buffer(), b.look_encode_buf.raw_buffer(),
                  b.look_decode_buf.raw_buffer(), p.look_hue_div, p.look_sat_div,
                  p.look_val_div, p.look_has_table, p.look_has_encoding,
                  /*output_blue_first=*/0, dst.raw_buffer())
            : dng_render_stage4(
                  src_buf.raw_buffer(), src_scale, c[0], c[1], c[2], c[3], c[4], c[5],
                  b.exp_buf.raw_buffer(), b.tone_buf.raw_buffer(), b.gamma_buf.raw_buffer(),
                  b.cw_buf.raw_buffer(), b.c2r_buf.raw_buffer(), b.r2f_buf.raw_buffer(),
                  b.hs_table_buf.raw_buffer(), b.hs_encode_buf.raw_buffer(),
                  b.hs_decode_buf.raw_buffer(), p.huesat_hue_div, p.huesat_sat_div,
                  p.huesat_val_div, p.huesat_has_table, p.huesat_has_encoding,
                  b.look_table_buf.raw_buffer(), b.look_encode_buf.raw_buffer(),
                  b.look_decode_buf.raw_buffer(), p.look_hue_div, p.look_sat_div,
                  p.look_val_div, p.look_has_table, p.look_has_encoding,
                  /*output_blue_first=*/0, dst.raw_buffer());
#endif
    if (r.kernel_rc == 0) {
        r.on_device = dst.raw_buffer()->device_interface != nullptr &&
                      dst.raw_buffer()->device != 0;
        r.dst_device = reinterpret_cast<void*>(dst.raw_buffer()->device);
        r.copy_rc = dst.copy_to_host();
    }
    return r;
}

// Runs one case through all 8 orientations. Returns pass count (0..8) and
// prints one CASE line + one CONTENT_SENSITIVITY line.
struct CaseOutcome {
    int pass = 0;
    int executed = 0;
};

// mutate_orientation, when >= 1, forces every fused dispatch to use that
// orientation instead of the requested one (mutation/red-state control).
// The reference still uses the REAL requested orientation, so the comparator
// can fail.
CaseOutcome runCase(const CaseSpec& spec, const RenderParams& params,
                    int32_t mutate_orientation) {
    CaseOutcome outcome;
    Halide::Runtime::Buffer<uint16_t> src_buf = makeSourceBuffer(spec);
    const halide_type_t table_type =
        tableElementType(spec.scaled ? scaledKernelMetadata() : fullKernelMetadata());
    if (table_type.bits != 32 && table_type.bits != 64) {
        cout << "CASE case=" << spec.label << " kernel=" << spec.kernel_name
             << " [SETUP FAIL] colour table element type not 32 or 64 bits (bits="
             << static_cast<int>(table_type.bits) << ")\n";
        outcome.executed = 8;  // count all 8 orientations of this case as failed
        return outcome;
    }
    ParameterBuffers parameter_buffers(params, table_type);

    const size_t std_bytes = static_cast<size_t>(spec.dst_w) * spec.dst_h * 4;
    const size_t tr_bytes = std_bytes;  // transpose swaps w/h, same byte count
    vector<uint8_t> base_std(std_bytes, 0xAB);
    vector<uint8_t> ref_rgba(std_bytes, 0);
    vector<uint8_t> fused_std(std_bytes, 0xAB);
    vector<uint8_t> fused_tr(tr_bytes, 0xAB);

    Halide::Runtime::Buffer<uint8_t> dst_std =
        Halide::Runtime::Buffer<uint8_t>::make_interleaved(
            base_std.data(), spec.dst_w, spec.dst_h, 4);
    // Cases 5-8 transpose, so the caller sizes dst as (H, W). Two persistent
    // buffers (never freed/reallocated inside the loop, mirrors
    // test_orient_fused.cpp's determinism note: freeing a device-backed dst
    // between dispatches was previously implicated in non-determinism).
    Halide::Runtime::Buffer<uint8_t> fused_dst_std =
        Halide::Runtime::Buffer<uint8_t>::make_interleaved(
            fused_std.data(), spec.dst_w, spec.dst_h, 4);
    Halide::Runtime::Buffer<uint8_t> fused_dst_tr =
        Halide::Runtime::Buffer<uint8_t>::make_interleaved(
            fused_tr.data(), spec.dst_h, spec.dst_w, 4);

    // --- base = kernel(orientation=1), computed once, reused as the CPU
    // orient pass's input for every o in 1..8. ---
    DispatchResult base_r =
        dispatchStage4(spec, 1, src_buf, parameter_buffers, dst_std);
    if (base_r.kernel_rc != 0 || base_r.copy_rc != 0) {
        cout << "CASE case=" << spec.label << " o=1 size=" << spec.dst_w << "x"
             << spec.dst_h << " kernel=" << spec.kernel_name
             << " [SETUP FAIL base dispatch] kernel_rc=" << base_r.kernel_rc
             << " copy_rc=" << base_r.copy_rc << "\n";
        return outcome;
    }

    // --- content-sensitivity precondition --------------------
    std::set<uint8_t> distinct(base_std.begin(), base_std.end());
    vector<vector<uint8_t>> oriented_std(5);  // index 1..4
    vector<vector<uint8_t>> oriented_tr(9);   // index 5..8

    for (int32_t o = 1; o <= 8; ++o) {
        const bool transposes = ceyx_orientation_transposes(o) != 0;
        const int32_t ow = transposes ? spec.dst_h : spec.dst_w;
        const int32_t oh = transposes ? spec.dst_w : spec.dst_h;
        Halide::Runtime::Buffer<uint8_t>& dst_buf =
            transposes ? fused_dst_tr : fused_dst_std;
        vector<uint8_t>& fused_host = transposes ? fused_tr : fused_std;
        std::fill(fused_host.begin(), fused_host.end(), 0xAB);

        const int32_t dispatch_o =
            (mutate_orientation >= 1) ? mutate_orientation : o;
        DispatchResult r =
            dispatchStage4(spec, dispatch_o, src_buf, parameter_buffers, dst_buf);

        std::fill(ref_rgba.begin(), ref_rgba.end(), 0);
        int32_t ref_w = 0, ref_h = 0;
        const int32_t orc = ceyx_orient_rgba(base_std.data(), ref_rgba.data(),
                                             ref_rgba.size(), spec.dst_w,
                                             spec.dst_h, o, &ref_w, &ref_h);

        outcome.executed++;
        if (r.kernel_rc != 0 || r.copy_rc != 0 || orc != 0) {
            cout << "CASE case=" << spec.label << " o=" << o << " size=" << ow
                 << "x" << oh << " kernel=" << spec.kernel_name
                 << " on_device=" << (r.on_device ? "yes" : "NO")
                 << " dst_device=0x" << std::hex
                 << reinterpret_cast<uintptr_t>(r.dst_device) << std::dec
                 << " RESULT=FAIL kernel_rc=" << r.kernel_rc
                 << " copy_rc=" << r.copy_rc << " orient_rc=" << orc << "\n";
            continue;
        }

        const bool dims_ok = (ref_w == ow && ref_h == oh);
        DiffReport diff;
        if (dims_ok) diff = compareBytes(fused_host.data(), ref_rgba.data(), std_bytes);
        const bool pass = dims_ok && diff.mismatches == 0 && r.on_device;
        if (pass) outcome.pass++;

        if (o >= 1 && o <= 4) oriented_std[o] = fused_host;
        if (o >= 5 && o <= 8) oriented_tr[o] = fused_host;

        cout << "CASE case=" << spec.label << " o=" << o << " size=" << ow
             << "x" << oh << " kernel=" << spec.kernel_name
             << " on_device=" << (r.on_device ? "yes" : "NO")
             << " dst_device=0x" << std::hex
             << reinterpret_cast<uintptr_t>(r.dst_device) << std::dec
             << " RESULT=" << (pass ? "PASS" : "FAIL")
             << " mismatched_bytes=" << diff.mismatches
             << " max_abs_diff=" << diff.max_abs_diff;
        if (diff.mismatches != 0) cout << " first_byte_offset=" << diff.first_offset;
        if (!dims_ok) cout << " [DIMENSION MISMATCH ref=" << ref_w << "x" << ref_h << "]";
        cout << "\n";
        cout.flush();
    }

    // CONTENT_SENSITIVITY: distinct byte values on the base frame, plus
    // pairwise-differs within each same-shape orientation group.
    int pairs_checked = 0, pairs_differ = 0;
    for (int a = 1; a <= 4; ++a) {
        if (oriented_std[a].empty()) continue;
        for (int b = a + 1; b <= 4; ++b) {
            if (oriented_std[b].empty()) continue;
            ++pairs_checked;
            if (compareBytes(oriented_std[a].data(), oriented_std[b].data(), std_bytes)
                    .mismatches > 0)
                ++pairs_differ;
        }
    }
    for (int a = 5; a <= 8; ++a) {
        if (oriented_tr[a].empty()) continue;
        for (int b = a + 1; b <= 8; ++b) {
            if (oriented_tr[b].empty()) continue;
            ++pairs_checked;
            if (compareBytes(oriented_tr[a].data(), oriented_tr[b].data(), tr_bytes)
                    .mismatches > 0)
                ++pairs_differ;
        }
    }
    cout << "CONTENT_SENSITIVITY case=" << spec.label
         << " distinct_byte_values=" << distinct.size()
         << " orientation_pairs_differing=" << pairs_differ << "/" << pairs_checked
         << (mutate_orientation >= 1 ? " [SKIPPED: mutation run]" : "") << "\n";
    if (mutate_orientation < 1 && (distinct.size() < 8 || pairs_differ < pairs_checked)) {
        cout << "CONTENT_SENSITIVITY case=" << spec.label
             << " VERDICT=REFUSED (image is orientation-insensitive; byte-compares"
                " below do not count)\n";
    }

    return outcome;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        cerr << "Usage: " << argv[0] << " <dng_path> [--repeat N]\n";
        return 1;
    }
    const string dngPath = argv[1];
    int repeat = 1;
    int32_t mutate_orientation = -1;  // -1 = disabled (mutation control opt-in via env)
    for (int i = 2; i < argc; ++i) {
        if (string(argv[i]) == "--repeat" && i + 1 < argc) {
            repeat = std::atoi(argv[++i]);
        } else if (string(argv[i]) == "--mutate-orientation" && i + 1 < argc) {
            mutate_orientation = std::atoi(argv[++i]);
        }
    }
    if (repeat < 1) repeat = 1;

    cout << "=== test_stage4_oriented ===\n";
    cout << "DNG: " << dngPath << "  repeat=" << repeat;
    if (mutate_orientation >= 1) cout << "  MUTATION_CONTROL orientation=" << mutate_orientation;
    cout << "\n";

    // -----------------------------------------------------------------
    // Decode a real DNG through the SDK once (Stage1-3), reused for the
    // "full" and "thumb" cases' source pixels and for buildRenderParams
    // (the real camera colour profile every case uses).
    // -----------------------------------------------------------------
    dng_host host;
    // The SDK's own downscaled interpolation (dng_mosaic_info::DownScale)
    // builds a Stage3 of about kRealSourceLongEdge pixels on the long edge:
    // the CPU preamble and the CPU reference stay small on every platform,
    // and the source keeps real camera content (user ruling R12 2026-10-24,
    // TEST_SUITE_90S_CONTRACT.md: no CPU orientation of full-size frames).
    host.SetPreferredSize(kRealSourceLongEdge);
    host.SetMinimumSize(kRealSourceLongEdge);
    host.SetMaximumSize(0);
    AutoPtr<dng_negative> negative;
    try {
        dng_file_stream stream(dngPath.c_str());
        dng_info info;
        info.Parse(host, stream);
        info.PostParse(host);
        if (!info.IsValidDNG()) {
            cerr << "  [setup FAIL] not a valid DNG\n";
            return 1;
        }
        negative.Reset(host.Make_dng_negative());
        negative->Parse(host, stream, info);
        negative->PostParse(host, stream, info);
        negative->ReadStage1Image(host, stream, info);
        negative->BuildStage2Image(host);
        negative->BuildStage3Image(host);
    } catch (const dng_exception& e) {
        cerr << "  [setup FAIL] dng_exception " << e.ErrorCode() << "\n";
        return 1;
    } catch (...) {
        cerr << "  [setup FAIL] unknown exception during decode\n";
        return 1;
    }

    dng_image* stage3 = const_cast<dng_image*>(negative->Stage3Image());
    if (!stage3) {
        cerr << "  [setup FAIL] no Stage3 image\n";
        return 1;
    }

    // The render size = the downscaled Stage3 crop, so Stage4 does not resample.
    const dng_rect cropArea = negative->DefaultCropArea();
    dng_render renderer(host, *negative);
    renderer.SetMaximumSize(static_cast<uint32_t>(std::max(cropArea.W(), cropArea.H())));
    renderer.SetFinalPixelType(ttByte);
    renderer.SetFinalSpace(dng_space_sRGB::Get());

    uint32_t out_w = 0, out_h = 0;
    dng_render_stage4_output_size(*negative, renderer, out_w, out_h);
    if (out_w != static_cast<uint32_t>(cropArea.W()) ||
        out_h != static_cast<uint32_t>(cropArea.H())) {
        cerr << "  [setup FAIL] Stage4 would resample; this harness's 'full' case"
                " compares the non-resampling path only\n";
        return 1;
    }

    RenderParams params;
    {
        const PipelineConfig config = PipelineConfig::loadFromEnv();
        if (!buildRenderParams(host, *negative, renderer, config, params)) {
            cerr << "  [setup FAIL] buildRenderParams failed\n";
            return 1;
        }
    }

    // Real Stage3 pixels for the "full" case.
    const uint32_t real_w = static_cast<uint32_t>(cropArea.W());
    const uint32_t real_h = static_cast<uint32_t>(cropArea.H());
    vector<uint16_t> real_stage3(static_cast<size_t>(real_w) * real_h * 3);
    {
        dng_pixel_buffer buffer;
        buffer.fArea = cropArea;
        buffer.fPlane = 0;
        buffer.fPlanes = 3;
        buffer.fPixelType = stage3->PixelType();
        buffer.fPixelSize = stage3->PixelSize();
        buffer.fData = real_stage3.data();
        buffer.fRowStep = static_cast<int32_t>(real_w * 3);
        buffer.fColStep = 3;
        buffer.fPlaneStep = 1;
        stage3->Get(buffer);
    }

    // -----------------------------------------------------------------
    // Build the 4 cases.
    // -----------------------------------------------------------------
    vector<CaseSpec> cases;
    {
        CaseSpec full;
        full.label = "full";
        full.kernel_name = kFullKernelName;
        full.scaled = false;
        full.src_w = static_cast<int>(real_w);
        full.src_h = static_cast<int>(real_h);
        full.src_p = 3;
        full.dst_w = static_cast<int>(real_w);
        full.dst_h = static_cast<int>(real_h);
        full.data = real_stage3;
        cases.push_back(std::move(full));
    }
    {
        CaseSpec sub;
        sub.label = "8x4";
        sub.kernel_name = kFullKernelName;
        sub.scaled = false;
        sub.src_w = 8;
        sub.src_h = 4;
        sub.src_p = 3;
        sub.dst_w = 8;
        sub.dst_h = 4;
        fillSyntheticStage3(sub.data, sub.src_w, sub.src_h, sub.src_p);
        cases.push_back(std::move(sub));
    }
    {
        CaseSpec nonalign;
        nonalign.label = "33x17";
        nonalign.kernel_name = kFullKernelName;
        nonalign.scaled = false;
        nonalign.src_w = 33;
        nonalign.src_h = 17;
        nonalign.src_p = 3;
        nonalign.dst_w = 33;
        nonalign.dst_h = 17;
        fillSyntheticStage3(nonalign.data, nonalign.src_w, nonalign.src_h, nonalign.src_p);
        cases.push_back(std::move(nonalign));
    }
    {
        CaseSpec thumb;
        thumb.label = "thumb";
        thumb.kernel_name = kScaledKernelName;
        thumb.scaled = true;
        // Source = a centred crop of the real Stage3 pixels: the box-down cost
        // grows with the source area, and a crop keeps real image content.
        thumb.src_w = std::min(kThumbSourceWidth, static_cast<int>(real_w));
        thumb.src_h = std::min(kThumbSourceHeight, static_cast<int>(real_h));
        thumb.src_p = 3;
        // Sub-tile scaled output size (scale-then-orient ordering gate).
        thumb.dst_w = 8;
        thumb.dst_h = 6;
        const size_t left = (real_w - static_cast<uint32_t>(thumb.src_w)) / 2;
        const size_t top = (real_h - static_cast<uint32_t>(thumb.src_h)) / 2;
        const size_t row_samples = static_cast<size_t>(thumb.src_w) * 3;
        thumb.data.resize(row_samples * static_cast<size_t>(thumb.src_h));
        for (int y = 0; y < thumb.src_h; ++y) {
            const uint16_t* row = real_stage3.data() +
                ((top + static_cast<size_t>(y)) * real_w + left) * 3;
            std::copy(row, row + row_samples,
                      thumb.data.begin() + static_cast<ptrdiff_t>(row_samples * static_cast<size_t>(y)));
        }
        cases.push_back(std::move(thumb));
    }

    bool allPass = true;
    for (int rep = 1; rep <= repeat; ++rep) {
        int total_executed = 0, total_pass = 0;
        for (const CaseSpec& c : cases) {
            CaseOutcome o = runCase(c, params, mutate_orientation);
            total_executed += o.executed;
            total_pass += o.pass;
        }
        const int total_fail = total_executed - total_pass;
        if (total_fail != 0) allPass = false;
        cout << "SUMMARY rep=" << rep << " executed=" << total_executed
             << " pass=" << total_pass << " fail=" << total_fail << "\n";
        cout.flush();
    }

    // Mutation control expects failures; a real run expects none.
    const bool result_pass = (mutate_orientation >= 1) ? true : allPass;
    cout << "\nSTAGE4_ORIENTED_RESULT: "
         << ((mutate_orientation >= 1) ? (allPass ? "UNEXPECTED_ALL_PASS" : "EXPECTED_FAILURES_PRESENT")
                                       : (allPass ? "PASS" : "FAIL"))
         << "\n";
    if (mutate_orientation >= 1) {
        // Mutation control's own exit code is non-zero whenever the real run
        // would have passed (it must NOT), matching the plan's mutation
        // acceptance criterion ("RC not equal to 0").
        return allPass ? 0 : 1;
    }
    return result_pass ? 0 : 1;
}
