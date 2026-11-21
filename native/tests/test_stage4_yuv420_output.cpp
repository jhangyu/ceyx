/* =========================================================================
 * mem8 v3 T12 milestone 4 — Y1..Y9, the yuv420 output arm's correctness suite.
 *
 * WHAT THIS FILE IS FOR, stated plainly because the surrounding evidence is
 * easy to over-read: everything committed before this file proved the yuv420
 * path is REACHABLE and CORRECTLY SHAPED — the kernel is dispatched, the
 * planes sit at the frozen offsets, the call returns 0. None of it looked at a
 * single pixel. Gotcha #93, F-T6-1 and F-T8-1 are three recorded cases in this
 * campaign where a GPU build compiled, ran, returned success and produced
 * wrong pixels. Y1..Y9 are the correctness story.
 *
 * EVERY CASE PRINTS TWO LABELS — the ROUTE it exercised and the ARM/BACKEND it
 * ran on. A verdict without both is not evidence; it is the ambiguity that
 * lets a single-route, single-arm pass be read as coverage (plan T12.3).
 *
 * LINKAGE: against the SHARED dng_decoder_native, never against the pipeline
 * sources compiled in. Compiling the pipeline into a test links none of the
 * shipping code, so a green from that shape says nothing about the artifact —
 * and "the symbol is not in the shipped binary" is precisely the failure this
 * campaign has already paid for (tests.cmake:1741-1749, 2026-09-06 lesson).
 *
 * CWD: run from the REPO ROOT. Sample paths are relative and a wrong cwd
 * reports "decode failed" for every file, which reads exactly like a
 * regression you just caused (t12-baton-3 §6).
 *
 * The pre-registered bounds and the red-first mutation list live in
 * native/tests/tmp/t12c-00-prereg.txt, written before any number existed.
 * ========================================================================= */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ceyx_decode_into.h"
#include "ceyx_encode_api.h"
#include "ceyx_yuv420_oracle.h"
#include "raw_ffi_api.h"
#include "test_report.h"
#include "test_environment.h"
/* T12.6 / Y7-B0: raw_fused_bayer_render_count(), the pipeline's own
 * fused-dispatch counter. Taken from the real header rather than re-declared
 * locally, so a signature change breaks the build instead of silently linking
 * to a different symbol. The header is plain-C-contract only (no Halide). */
#include "raw_gpu_pipeline.h"

/* Y4a talks to libjpeg-turbo DIRECTLY rather than through the dylib's still
 * surface. That is not a shortcut, it is the only available route and it is
 * also the stronger one:
 *   - ceyx_still_decode_rgba has NO libjpeg arm. still_ffi_api.cpp:137-144
 *     returns 0 from ceyx_still_decode_supports(kCeyxFormatJpeg) ON PURPOSE
 *     and a JPEG path returns kCeyxStillErrOpenFailed (-502), so that surface
 *     cannot serve as the oracle.
 *   - jpeg_read_raw_data hands back libjpeg's OWN downsampled Y/Cb/Cr planes.
 *     Comparing planes to planes tests the forward transform, the rounding
 *     convention and the 2x2 box bias head-on, instead of inferring them
 *     through an RGB round trip that also drags in an upsampler we
 *     deliberately do not share.
 */
#include <jpeglib.h>
#include <setjmp.h>

namespace {

/* ---------------------------------------------------------------------- */
/* Harness                                                                 */
/* ---------------------------------------------------------------------- */

/* The raw_ffi_api.h yuv420 layout, restated independently of the library:
 * Y at 0, Cb at align(w*h), Cr at align(Cb + cw*ch), total align(Cr + cw*ch),
 * align = round up to 256 bytes. */
struct PlaneSpans {
    size_t offset[3];
    size_t total;
};

PlaneSpans plane_spans(int32_t w, int32_t h) {
    const auto align = [](size_t v) { return (v + 255) / 256 * 256; };
    const size_t luma = static_cast<size_t>(w) * h;
    const size_t chroma = static_cast<size_t>((w + 1) / 2) * ((h + 1) / 2);
    PlaneSpans s{{0, align(luma), 0}, 0};
    s.offset[2] = align(s.offset[1] + chroma);
    s.total = align(s.offset[2] + chroma);
    return s;
}

int g_pass = 0;
int g_fail = 0;
int g_na = 0;

/* A case's verdict line. `route` and `arm` are MANDATORY — see the header. */
/* The per-check time line run_tests.py judges: the time since the previous verdict. */
void time_check(const char *ycase, const char *route, const char *arm) {
    char name[160];
    snprintf(name, sizeof(name), "%s route=%s arm=%s", ycase, route, arm);
    test_report::reportDuration("Stage4Yuv420", name);
}

void verdict(const char *ycase, const char *route, const char *arm, bool ok,
             const char *detail) {
    time_check(ycase, route, arm);
    printf("[%s] route=%s arm=%s -> %s | %s\n", ycase, route, arm,
           ok ? "PASS" : "FAIL", detail);
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
    }
}

void verdict_na(const char *ycase, const char *route, const char *arm,
                const char *reason) {
    time_check(ycase, route, arm);
    /* An N/A is recorded WITH ITS REASON and never omitted (plan T12.4 note
     * 1: an empty cell is a FAIL). */
    printf("[%s] route=%s arm=%s -> N/A | %s\n", ycase, route, arm, reason);
    ++g_na;
}

/* 64-bit content hash: FNV-1a's xor-multiply step applied to 8-byte words
 * (then the tail bytes), one multiply per word instead of per byte. Used only
 * to publish a value the on-device run of this same binary can be compared
 * against; every assertion compares the bytes themselves. */
uint64_t content_hash64(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    size_t i = 0;
    for (; i + sizeof(uint64_t) <= n; i += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, p + i, sizeof(word));
        h ^= word;
        h *= 1099511628211ULL;
    }
    for (; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* The one place this file is allowed to name the host arm. On a split-kernel
 * build the same binary reports the Vulkan arm, so the on-device artifact
 * self-describes rather than relying on the reader to remember which machine
 * produced it. */
const char *host_arm() {
#if defined(DNG_STAGE4_SPLIT_KERNEL)
    return "B-two-stage-VULKAN-split";
#else
    return "B-two-stage-METAL-nonsplit";
#endif
}

/* The two kinds of destination production callers pass a decode:
 *   kPoolSlot  — ceyx_pool_aligned_alloc memory (the Dart buffer pool's
 *                pooled buffers): GPU-visible host memory the kernel writes
 *                in place, no temporary buffer and no copy-back;
 *   kPlainHost — ordinary heap memory (unpooled buffers): the decode renders
 *                into a temporary and copies the result back.
 * Decodes default to kPoolSlot; Y1 and Y6 put one decode of their identity
 * pair in kPlainHost, so the copy-back path stays pixel-compared on the RAW
 * and DNG routes, and Y5's scratch counters read kPlainHost decodes (the
 * case the scratch would be taken in). Neither kind is zero-filled: a decode
 * writes every byte, the yuv420 alignment gaps included
 * (dng_render_halide.cpp zeroes them). */
enum class Destination { kPoolSlot, kPlainHost };

class DecodeBytes {
public:
    DecodeBytes() = default;
    DecodeBytes(const DecodeBytes &) = delete;
    DecodeBytes &operator=(const DecodeBytes &) = delete;
    ~DecodeBytes() { release(); }

    /* False, with a line naming the request, when no memory is available. */
    bool allocate(size_t byte_count, Destination destination) {
        release();
        destination_ = destination;
        data_ = destination == Destination::kPoolSlot
                    ? static_cast<uint8_t *>(ceyx_pool_aligned_alloc(byte_count))
                    : new (std::nothrow) uint8_t[byte_count];
        size_ = data_ ? byte_count : 0;
        if (!data_)
            printf("[harness] %s allocation of %zu bytes failed\n",
                   destination == Destination::kPoolSlot
                       ? "ceyx_pool_aligned_alloc"
                       : "heap",
                   byte_count);
        return data_ != nullptr;
    }
    uint8_t *data() { return data_; }
    const uint8_t *data() const { return data_; }
    size_t size() const { return size_; }
    uint8_t &operator[](size_t i) { return data_[i]; }
    const uint8_t &operator[](size_t i) const { return data_[i]; }

private:
    void release() {
        if (destination_ == Destination::kPoolSlot)
            ceyx_pool_aligned_free(data_);
        else
            delete[] data_;
        data_ = nullptr;
        size_ = 0;
    }

    Destination destination_ = Destination::kPoolSlot;
    uint8_t *data_ = nullptr;
    size_t size_ = 0;
};

/* The error a decode helper reports when its destination cannot be
 * allocated (the harness line above names the size). */
constexpr int32_t kDestinationAllocationFailed = -998;

struct Rgba {
    DecodeBytes bytes;
    int32_t w = 0;
    int32_t h = 0;
};

/* Decode a file as RGBA8 through the FORMAT-AGNOSTIC entry (the default path
 * every existing caller uses). */
bool decode_rgba8_default(const char *path, Rgba *out, int32_t *err,
                          Destination destination = Destination::kPoolSlot) {
    int32_t w = 0, h = 0;
    if (ceyx_probe_output_size(path, 0, &w, &h) != 0) return false;
    out->w = w;
    out->h = h;
    if (!out->bytes.allocate(static_cast<size_t>(w) * h * 4, destination)) {
        if (err) *err = kDestinationAllocationFailed;
        return false;
    }
    DngResult *r =
        ceyx_decode_into_buffer(path, 0, out->bytes.data(), out->bytes.size());
    const bool ok = (r != nullptr && r->error_code == 0);
    if (err) *err = r ? r->error_code : -999;
    if (r) dng_free_result(r);
    return ok;
}

/* Decode a file as RGBA8 through the FORMAT-TAKING entry with an explicit
 * rgba8 request. */
bool decode_rgba8_format(const char *path, Rgba *out,
                         CeyxYuv420PlaneDescriptor *planes, int32_t *err,
                         Destination destination = Destination::kPoolSlot) {
    int32_t w = 0, h = 0;
    int64_t bytes = 0;
    if (ceyx_probe_output_size_format(path, 0, kCeyxOutputFormatRgba8, &w, &h,
                                      &bytes) != 0)
        return false;
    out->w = w;
    out->h = h;
    if (!out->bytes.allocate(static_cast<size_t>(bytes), destination)) {
        if (err) *err = kDestinationAllocationFailed;
        return false;
    }
    DngResult *r = ceyx_decode_into_buffer_format(path, 0, out->bytes.data(),
                                                  out->bytes.size(),
                                                  kCeyxOutputFormatRgba8,
                                                  planes);
    const bool ok = (r != nullptr && r->error_code == 0);
    if (err) *err = r ? r->error_code : -999;
    if (r) dng_free_result(r);
    return ok;
}

struct Yuv {
    DecodeBytes bytes;
    CeyxYuv420PlaneDescriptor planes{};
    int32_t w = 0;
    int32_t h = 0;
};

bool decode_yuv420(const char *path, Yuv *out, int32_t *err,
                   Destination destination = Destination::kPoolSlot) {
    int32_t w = 0, h = 0;
    int64_t bytes = 0;
    if (ceyx_probe_output_size_format(path, 0, kCeyxOutputFormatYuv420, &w, &h,
                                      &bytes) != 0)
        return false;
    out->w = w;
    out->h = h;
    if (!out->bytes.allocate(static_cast<size_t>(bytes), destination)) {
        if (err) *err = kDestinationAllocationFailed;
        return false;
    }
    memset(&out->planes, 0, sizeof(out->planes));
    out->planes.struct_size = static_cast<uint32_t>(sizeof(out->planes));
    DngResult *r = ceyx_decode_into_buffer_format(
        path, 0, out->bytes.data(), out->bytes.size(), kCeyxOutputFormatYuv420,
        &out->planes);
    const bool ok = (r != nullptr && r->error_code == 0);
    if (err) *err = r ? r->error_code : -999;
    if (r) dng_free_result(r);
    return ok;
}

/* ---------------------------------------------------------------------- */
/* Shared default-route decodes                                            */
/*                                                                        */
/* Several cases read the SAME default-route decode of the same file (no  */
/* route flag set, fusion on): Y4b's rgba8 reference and yuv420 output,    */
/* Y7/Y13/Y14's arm A, Y8, Y9, Y12's A legs. Each such decode runs once   */
/* per process, on first use, and every fused-dispatch counter is read    */
/* immediately around it, so a case's per-arm counter delta is the delta  */
/* of exactly that decode. Each case still decodes on its own when run    */
/* alone (argv[1] filter). Decodes made under a route flag (arm B, Y11's  */
/* yuv420 leg, Y12's B legs) and Y5's scratch-counter decodes are never   */
/* shared; Y11's reference (default route) is.                            */
/* ---------------------------------------------------------------------- */
struct FusedCounterDeltas {
    uint64_t bayer = 0;
    uint64_t xtrans = 0;
    uint64_t linear_rgb = 0;
};

struct FusedCounters {
    uint64_t bayer = raw_fused_bayer_render_count();
    uint64_t xtrans = raw_fused_xtrans_render_count();
    uint64_t linear_rgb = raw_fused_linear_rgb_render_count();

    FusedCounterDeltas since() const {
        const FusedCounters now;
        return {now.bayer - bayer, now.xtrans - xtrans,
                now.linear_rgb - linear_rgb};
    }
};

struct SharedRgba {
    bool ok = false;
    int32_t err = 0;
    Rgba rgba;
    FusedCounterDeltas deltas;
    bool host_forward_built = false;
    std::vector<uint8_t> host_forward_yuv; /* oracle_forward_yuv420(rgba) */
};

struct SharedYuv {
    bool ok = false;
    int32_t err = 0;
    Yuv yuv;
    FusedCounterDeltas deltas;
};

SharedRgba &shared_rgba8_default(const char *path) {
    static std::map<std::string, SharedRgba> decodes;
    const auto found = decodes.find(path);
    if (found != decodes.end()) return found->second;
    SharedRgba &entry = decodes[path];
    const FusedCounters before;
    entry.ok = decode_rgba8_default(path, &entry.rgba, &entry.err);
    entry.deltas = before.since();
    return entry;
}

const SharedYuv &shared_yuv420(const char *path) {
    static std::map<std::string, SharedYuv> decodes;
    const auto found = decodes.find(path);
    if (found != decodes.end()) return found->second;
    SharedYuv &entry = decodes[path];
    const FusedCounters before;
    entry.ok = decode_yuv420(path, &entry.yuv, &entry.err);
    entry.deltas = before.since();
    return entry;
}

/* Delta statistics between two same-extent RGBA8 images, alpha ignored. */
struct DeltaStats {
    double mean[3] = {0, 0, 0};
    int32_t max_abs = 0;
    double fraction_within_16 = 0.0;
};

/* Runs band_function(begin, end) over [0, count) split into contiguous bands,
 * one std::thread per band (the caller takes band 0). Full-frame host work
 * (forward control, comparisons) is per-pixel independent, so a band split
 * gives the same bytes as the serial loop. */
constexpr unsigned kHostBandThreadLimit = 8;

template <typename BandFunction>
void run_bands(size_t count, BandFunction band_function) {
    const unsigned hardware_threads = std::thread::hardware_concurrency();
    size_t band_count = hardware_threads ? hardware_threads : 1;
    if (band_count > kHostBandThreadLimit) band_count = kHostBandThreadLimit;
    if (band_count > count) band_count = count;
    if (band_count <= 1) {
        band_function(size_t{0}, count, size_t{0});
        return;
    }
    std::vector<std::thread> workers;
    for (size_t band = 1; band < band_count; ++band)
        workers.emplace_back(band_function, count * band / band_count,
                             count * (band + 1) / band_count, band);
    band_function(size_t{0}, count / band_count, size_t{0});
    for (std::thread &worker : workers) worker.join();
}

/* Host-only work (hashing, the host-forward control, comparisons) run on its
 * own thread while the caller's next decode runs; join() before reading what
 * it wrote. It never decodes and never touches a route flag, so the decode
 * it overlaps keeps its own fused-dispatch counter delta. */
class HostWork {
public:
    template <typename Work>
    explicit HostWork(Work work) : thread_(std::move(work)) {}
    HostWork(const HostWork &) = delete;
    HostWork &operator=(const HostWork &) = delete;
    ~HostWork() { join(); }
    void join() {
        if (thread_.joinable()) thread_.join();
    }

private:
    std::thread thread_;
};

DeltaStats compare_rgb(const uint8_t *a, const uint8_t *b, size_t pixels) {
    /* Per-band partials. Each acc[c] is a sum of integers below 2^53, so a
     * double sum is exact in any order and the totals equal the serial ones. */
    struct Partial {
        double acc[3] = {0, 0, 0};
        int32_t max_abs = 0;
        size_t within = 0;
    };
    std::vector<Partial> partials(kHostBandThreadLimit);
    run_bands(pixels, [&](size_t begin, size_t end, size_t band) {
        Partial &p = partials[band];
        for (size_t i = begin; i < end; ++i) {
            int32_t worst = 0;
            for (int c = 0; c < 3; ++c) {
                const int32_t d = static_cast<int32_t>(a[i * 4 + c]) -
                                  static_cast<int32_t>(b[i * 4 + c]);
                const int32_t ad = d < 0 ? -d : d;
                p.acc[c] += ad;
                if (ad > worst) worst = ad;
                if (ad > p.max_abs) p.max_abs = ad;
            }
            if (worst <= 16) ++p.within;
        }
    });
    DeltaStats s;
    double acc[3] = {0, 0, 0};
    size_t within = 0;
    for (const Partial &p : partials) {
        for (int c = 0; c < 3; ++c) acc[c] += p.acc[c];
        if (p.max_abs > s.max_abs) s.max_abs = p.max_abs;
        within += p.within;
    }
    for (int c = 0; c < 3; ++c) s.mean[c] = pixels ? acc[c] / pixels : 0.0;
    s.fraction_within_16 = pixels ? static_cast<double>(within) / pixels : 0.0;
    return s;
}

/* Byte-for-byte comparison of two same-length spans: the largest |delta|, the
 * number of differing bytes and the index of the first one (0 when none).
 * Banded like compare_rgb; the totals equal the serial loop's. */
struct ByteDiff {
    int32_t max_abs = 0;
    size_t diff_count = 0;
    size_t first_diff = 0;
};

ByteDiff compare_bytes(const uint8_t *a, const uint8_t *b, size_t count) {
    std::vector<ByteDiff> partials(kHostBandThreadLimit);
    run_bands(count, [&](size_t begin, size_t end, size_t band) {
        ByteDiff &p = partials[band];
        for (size_t i = begin; i < end; ++i) {
            const int32_t d =
                static_cast<int32_t>(a[i]) - static_cast<int32_t>(b[i]);
            const int32_t ad = d < 0 ? -d : d;
            if (ad > p.max_abs) p.max_abs = ad;
            if (ad != 0) {
                if (p.diff_count == 0) p.first_diff = i;
                ++p.diff_count;
            }
        }
    });
    /* Bands are contiguous and in index order, so the first band with a
     * difference holds the first differing index. */
    ByteDiff total;
    for (const ByteDiff &p : partials) {
        if (p.max_abs > total.max_abs) total.max_abs = p.max_abs;
        if (total.diff_count == 0 && p.diff_count != 0)
            total.first_diff = p.first_diff;
        total.diff_count += p.diff_count;
    }
    return total;
}

/* Build yuv420 planes (plane_spans layout, zero padding) from RGBA8 using the
 * ORACLE's forward direction — the same symbols the kernels build their
 * Halide Exprs from. Used only by Y4a, whose independent authority is
 * libjpeg, not this function. */
void oracle_forward_yuv420(const uint8_t *rgba, int32_t w, int32_t h,
                           std::vector<uint8_t> *out) {
    namespace o = ceyx::yuv420;
    const int32_t cw = o::chroma_extent(w);
    const int32_t ch = o::chroma_extent(h);
    const PlaneSpans spans = plane_spans(w, h);
    out->assign(spans.total, 0);
    uint8_t *y_plane = out->data();
    uint8_t *cb_plane = y_plane + spans.offset[1];
    uint8_t *cr_plane = y_plane + spans.offset[2];

    /* Bands of chroma rows: chroma row cy reads only full rows 2cy and
     * 2cy+1, whose Cb/Cr the band converts into its own two-row buffers
     * first (row 1 repeats row 0 past an odd bottom edge). */
    run_bands(static_cast<size_t>(ch), [&](size_t band_begin, size_t band_end,
                                           size_t) {
        std::vector<uint8_t> cb_rows(static_cast<size_t>(w) * 2);
        std::vector<uint8_t> cr_rows(static_cast<size_t>(w) * 2);
        for (int32_t cy = static_cast<int32_t>(band_begin);
             cy < static_cast<int32_t>(band_end); ++cy) {
            const int32_t y0 = cy * 2;
            const int32_t row_count = (y0 + 1 < h) ? 2 : 1;
            for (int32_t row = 0; row < row_count; ++row) {
                const int32_t yy = y0 + row;
                for (int32_t xx = 0; xx < w; ++xx) {
                    const size_t i = static_cast<size_t>(yy) * w + xx;
                    const int32_t r = rgba[i * 4 + 0];
                    const int32_t g = rgba[i * 4 + 1];
                    const int32_t b = rgba[i * 4 + 2];
                    y_plane[i] = o::luma_from_rgb(r, g, b);
                    /* libjpeg converts EVERY pixel to Cb/Cr and downsamples
                     * the CHROMA; it does not average RGB and convert once.
                     * The two differ by rounding, and "only by rounding" is
                     * the size of the bound this feeds (t12-baton-1 §5
                     * note 3). */
                    cb_rows[static_cast<size_t>(row) * w + xx] =
                        o::cb_from_rgb(r, g, b);
                    cr_rows[static_cast<size_t>(row) * w + xx] =
                        o::cr_from_rgb(r, g, b);
                }
            }
            const size_t bottom = row_count == 2 ? static_cast<size_t>(w) : 0;
            for (int32_t cx = 0; cx < cw; ++cx) {
                const int32_t x0 = cx * 2;
                const int32_t x1 = (x0 + 1 < w) ? x0 + 1 : x0;
                const size_t ci = static_cast<size_t>(cy) * cw + cx;
                cb_plane[ci] = o::box_average_2x2(
                    cb_rows[x0], cb_rows[x1], cb_rows[bottom + x0],
                    cb_rows[bottom + x1], cx);
                cr_plane[ci] = o::box_average_2x2(
                    cr_rows[x0], cr_rows[x1], cr_rows[bottom + x0],
                    cr_rows[bottom + x1], cx);
            }
        }
    });
}

/* The host-forward control of a shared rgba8 decode, built once. */
const std::vector<uint8_t> &shared_host_forward(SharedRgba &entry) {
    if (!entry.host_forward_built) {
        oracle_forward_yuv420(entry.rgba.bytes.data(), entry.rgba.w,
                              entry.rgba.h, &entry.host_forward_yuv);
        entry.host_forward_built = true;
    }
    return entry.host_forward_yuv;
}

/* ====================================================================== */
/* Y1 — DEFAULT-PATH INVARIANCE                                           */
/*                                                                        */
/* The additive change must not have leaked into the rgba8 path. Two       */
/* independent assertions, because each is blind to what the other sees:   */
/*   (a) the format-agnostic entry and an explicit rgba8 request produce    */
/*       BYTE-IDENTICAL output — byte-identity is achievable here precisely */
/*       because nothing about the RGBA arm changes;                        */
/*   (b) the descriptor is ZEROED for an rgba8 request (there are no        */
/*       planes) while struct_size survives — a descriptor that came back   */
/*       populated would mean a yuv420 layout was published for a 4 B/px    */
/*       buffer.                                                            */
/* (a) compares the two entries against each other, so a change that moves */
/* both together stays green here; the rgba8 output itself is pinned by     */
/* test_raw_end_to_end's sha256 gate (raw_bayer_output_hashes.json).        */
/* ====================================================================== */
void run_y1(const char *path, const char *route) {
    const SharedRgba &shared_default = shared_rgba8_default(path);
    const Rgba &via_default = shared_default.rgba;
    Rgba via_format;
    CeyxYuv420PlaneDescriptor planes{};
    memset(&planes, 0, sizeof(planes));
    planes.struct_size = static_cast<uint32_t>(sizeof(planes));
    int32_t e2 = 0;
    char detail[1024];

    if (!shared_default.ok) {
        snprintf(detail, sizeof(detail),
                 "%s: default rgba8 decode failed err=%d", path,
                 shared_default.err);
        verdict("Y1", route, host_arm(), false, detail);
        return;
    }
    if (!decode_rgba8_format(path, &via_format, &planes, &e2,
                             Destination::kPlainHost)) {
        snprintf(detail, sizeof(detail),
                 "%s: format-entry rgba8 decode failed err=%d", path, e2);
        verdict("Y1", route, host_arm(), false, detail);
        return;
    }

    const bool same_extent = (via_default.w == via_format.w &&
                              via_default.h == via_format.h);
    const bool identical =
        same_extent && via_default.bytes.size() == via_format.bytes.size() &&
        memcmp(via_default.bytes.data(), via_format.bytes.data(),
               via_default.bytes.size()) == 0;

    bool descriptor_zeroed =
        planes.struct_size == sizeof(CeyxYuv420PlaneDescriptor);
    for (int i = 0; i < 3; ++i) {
        descriptor_zeroed = descriptor_zeroed &&
                            planes.plane_base[i] == nullptr &&
                            planes.plane_width[i] == 0 &&
                            planes.plane_height[i] == 0 &&
                            planes.plane_row_stride[i] == 0;
    }

    snprintf(detail, sizeof(detail),
             "%s %dx%d identical=%d descriptor_zeroed_for_rgba8=%d", path,
             via_default.w, via_default.h, identical ? 1 : 0,
             descriptor_zeroed ? 1 : 0);
    verdict("Y1", route, host_arm(), identical && descriptor_zeroed, detail);
}

/* ====================================================================== */
/* Y2 — DESTINATION BYTE COUNT                                            */
/*                                                                        */
/* Expected values are LITERALS. Recomputing them with the same expression */
/* the code under test uses is tautological and would pass on a broken      */
/* implementation (plan T12.3 Y9's rule, which applies equally here).      */
/* The odd-extent rows are the ones mutation M1 turns red; the even rows   */
/* are the control that must STAY green, because that contrast is what      */
/* shows the odd assertions are capable of failing at all.                  */
/* ====================================================================== */
void run_y2() {
    struct Row {
        int32_t w, h;
        int64_t expect_yuv;  /* literal, hand-computed */
        int64_t expect_rgba; /* literal, hand-computed */
        const char *note;
    };
    /* Hand-computed, shown so a reader can check them without running
     * (align = round up to 256; Cb = align(luma), Cr = align(Cb + chroma),
     * total = align(Cr + chroma)):
     *   6024x4024: luma 24240576 -> Cb 24240640; chroma 3012*2012 = 6060144
     *              -> Cr 30300928; total align(36361072)        = 36361216
     *   6000x4000: Cb 24000000; chroma 6000000 -> Cr 30000128;   = 36000256
     *   6246x4170: luma 26045820 -> Cb 26045952; chroma 3123*2085 = 6511455
     *              -> Cr 32557568; total align(39069023)        = 39069184
     *   7x5, 9x9, 1x1 ODD: Cb 256, Cr 512, total                 = 768
     *   6025x4024 ODD W: Cb 24244736; chroma 3013*2012 = 6062156
     *              -> Cr 30307072; total align(36369228)        = 36369408
     *   6024x4025 ODD H: Cb 24246784; chroma 3012*2013 = 6063156
     *              -> Cr 30310144; total align(36373300)        = 36373504
     */
    const Row rows[] = {
        {6024, 4024, 36361216, 96962304, "even (raw_sample.arw)"},
        {6000, 4000, 36000256, 96000000, "even (dng samples)"},
        {6246, 4170, 39069184, 104183280, "even (fuji_xt3.raf)"},
        {7, 5, 768, 140, "ODD w and ODD h"},
        {9, 9, 768, 324, "ODD w and ODD h"},
        {1, 1, 768, 4, "ODD minimum"},
        {6025, 4024, 36369408, 96978400, "ODD w, even h"},
        {6024, 4025, 36373504, 96986400, "even w, ODD h"},
    };
    for (const Row &r : rows) {
        const int64_t got_yuv =
            ceyx_output_format_byte_count(kCeyxOutputFormatYuv420, r.w, r.h);
        const int64_t got_rgba =
            ceyx_output_format_byte_count(kCeyxOutputFormatRgba8, r.w, r.h);
        char detail[320];
        snprintf(detail, sizeof(detail),
                 "%dx%d %s yuv=%" PRId64 " (expect %" PRId64 ") rgba=%" PRId64
                 " (expect %" PRId64 ")",
                 r.w, r.h, r.note, got_yuv, r.expect_yuv, got_rgba,
                 r.expect_rgba);
        verdict("Y2", "arithmetic", "format-agnostic",
                got_yuv == r.expect_yuv && got_rgba == r.expect_rgba, detail);
    }

    /* Rejection cases: an unknown format and a non-positive extent must
     * return -1, never a plausible number a caller would allocate against. */
    const bool rejects =
        ceyx_output_format_byte_count(2, 16, 16) == -1 &&
        ceyx_output_format_byte_count(-1, 16, 16) == -1 &&
        ceyx_output_format_byte_count(kCeyxOutputFormatYuv420, 0, 16) == -1 &&
        ceyx_output_format_byte_count(kCeyxOutputFormatYuv420, 16, -3) == -1;
    verdict("Y2", "arithmetic", "format-agnostic", rejects,
            "unknown format and non-positive extents all return -1");

    /* And the probe agrees with the contract function for a real file. */
    int32_t w = 0, h = 0;
    int64_t probe_bytes = 0;
    const int32_t rc = ceyx_probe_output_size_format(
        "image_samples/raw_sample.arw", 0, kCeyxOutputFormatYuv420, &w, &h,
        &probe_bytes);
    char detail[256];
    snprintf(detail, sizeof(detail),
             "probe rc=%d %dx%d bytes=%" PRId64 " (expect 6024x4024 36361216)",
             rc, w, h, probe_bytes);
    verdict("Y2", "bayer-arw", host_arm(),
            rc == 0 && w == 6024 && h == 4024 && probe_bytes == 36361216,
            detail);
}

/* ====================================================================== */
/* Y4a — FIDELITY AGAINST REAL libjpeg, PLANE FOR PLANE (non-circular)    */
/*                                                                        */
/* Asserting our conversion against the oracle it was transcribed from    */
/* CANNOT FAIL — that is the shape this campaign keeps catching. The      */
/* independent authority has to be libjpeg itself.                        */
/*                                                                        */
/* ROUTE, and why it is not the obvious one: ceyx_still_decode_rgba has   */
/* NO libjpeg arm (still_ffi_api.cpp:137-144 returns 0 from               */
/* ceyx_still_decode_supports(kCeyxFormatJpeg) on purpose, and a JPEG     */
/* path answers kCeyxStillErrOpenFailed). So this case compresses with    */
/* libjpeg-turbo directly and reads the result back with                  */
/* jpeg_read_raw_data, which hands over libjpeg's OWN downsampled Y, Cb   */
/* and Cr planes.                                                        */
/*                                                                        */
/* Plane-for-plane is the STRONGER comparison, not a consolation:         */
/*   - it tests the forward matrix, BOTH rounding terms (luma adds        */
/*     ONE_HALF, chroma adds CBCR_OFFSET + ONE_HALF - 1) and the 2x2 box  */
/*     bias DIRECTLY, instead of inferring them through an RGB round trip;*/
/*   - it never involves an upsampler, so it cannot be confounded by      */
/*     libjpeg's fancy triangular upsample, which our inverse             */
/*     deliberately does not share.                                       */
/*                                                                        */
/* CONTENT IS FLAT SINGLE COLOURS at quality 100: a constant block's DCT  */
/* is its DC term alone, so the round trip is exact and the coefficients  */
/* and rounding convention are the only things the comparison can see.    */
/* The saturated primaries and the two range extremes are included        */
/* because a dropped `- 1` in the chroma rounding shows up at the top of  */
/* the range and nowhere else.                                            */
/*                                                                        */
/* The second half of the case then feeds LIBJPEG'S OWN PLANES through    */
/* the exported ceyx_yuv420_to_rgba8 and checks the colour comes back —   */
/* which is what exercises the INVERSE against data we did not produce.   */
/* ====================================================================== */
struct JpegErrTrap {
    struct jpeg_error_mgr base;
    jmp_buf escape;
};

void jpeg_trap_error(j_common_ptr cinfo) {
    JpegErrTrap *t = reinterpret_cast<JpegErrTrap *>(cinfo->err);
    longjmp(t->escape, 1);
}

/* Compress `rgb` (packed RGB, 3 B/px) at quality `q` with 4:2:0 subsampling,
 * then decompress it in RAW mode and hand back libjpeg's downsampled planes.
 * Returns false if libjpeg raised at any point. */
bool libjpeg_roundtrip_planes(const uint8_t *rgb, int32_t w, int32_t h,
                              int q, std::vector<uint8_t> *out_y,
                              std::vector<uint8_t> *out_cb,
                              std::vector<uint8_t> *out_cr, int32_t *out_cw,
                              int32_t *out_ch, const char **why) {
    uint8_t *buf = nullptr;
    unsigned long buf_len = 0;

    {
        struct jpeg_compress_struct cinfo;
        JpegErrTrap jerr;
        cinfo.err = jpeg_std_error(&jerr.base);
        jerr.base.error_exit = jpeg_trap_error;
        if (setjmp(jerr.escape)) {
            jpeg_destroy_compress(&cinfo);
            if (buf) free(buf);
            *why = "libjpeg raised during compress";
            return false;
        }
        jpeg_create_compress(&cinfo);
        jpeg_mem_dest(&cinfo, &buf, &buf_len);
        cinfo.image_width = static_cast<JDIMENSION>(w);
        cinfo.image_height = static_cast<JDIMENSION>(h);
        cinfo.input_components = 3;
        cinfo.in_color_space = JCS_RGB;
        jpeg_set_defaults(&cinfo);
        jpeg_set_quality(&cinfo, q, TRUE);
        /* 4:2:0 explicitly rather than by default, so the case states the
         * sampling it is testing instead of inheriting it. */
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 2;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;
        jpeg_start_compress(&cinfo, TRUE);
        while (cinfo.next_scanline < cinfo.image_height) {
            JSAMPROW row = const_cast<JSAMPROW>(
                rgb + static_cast<size_t>(cinfo.next_scanline) * w * 3);
            jpeg_write_scanlines(&cinfo, &row, 1);
        }
        jpeg_finish_compress(&cinfo);
        jpeg_destroy_compress(&cinfo);
    }

    {
        struct jpeg_decompress_struct dinfo;
        JpegErrTrap jerr;
        dinfo.err = jpeg_std_error(&jerr.base);
        jerr.base.error_exit = jpeg_trap_error;
        if (setjmp(jerr.escape)) {
            jpeg_destroy_decompress(&dinfo);
            free(buf);
            *why = "libjpeg raised during decompress";
            return false;
        }
        jpeg_create_decompress(&dinfo);
        jpeg_mem_src(&dinfo, buf, buf_len);
        jpeg_read_header(&dinfo, TRUE);
        /* RAW mode: no colour conversion, no upsampling. The planes come out
         * exactly as libjpeg stored them. */
        dinfo.raw_data_out = TRUE;
        dinfo.out_color_space = JCS_YCbCr;
        jpeg_start_decompress(&dinfo);

        const int32_t cw = (w + 1) / 2;
        const int32_t ch = (h + 1) / 2;
        /* libjpeg writes in MCU-row units and pads its internal planes up to a
         * multiple of the sampling factor times DCTSIZE, so the buffers must be
         * allocated to the PADDED height or jpeg_read_raw_data writes past
         * them. The padded rows are then discarded. */
        const int32_t y_stride =
            static_cast<int32_t>(dinfo.comp_info[0].width_in_blocks) * DCTSIZE;
        const int32_t c_stride =
            static_cast<int32_t>(dinfo.comp_info[1].width_in_blocks) * DCTSIZE;
        const int mcu_rows = dinfo.max_v_samp_factor * DCTSIZE;
        const int32_t y_alloc_h =
            ((h + mcu_rows - 1) / mcu_rows) * mcu_rows;
        const int32_t c_alloc_h = y_alloc_h / 2;

        std::vector<uint8_t> y_buf(static_cast<size_t>(y_stride) * y_alloc_h);
        std::vector<uint8_t> cb_buf(static_cast<size_t>(c_stride) * c_alloc_h);
        std::vector<uint8_t> cr_buf(static_cast<size_t>(c_stride) * c_alloc_h);

        std::vector<JSAMPROW> y_rows(mcu_rows), cb_rows(mcu_rows / 2),
            cr_rows(mcu_rows / 2);
        while (dinfo.output_scanline < dinfo.output_height) {
            const int32_t sl = static_cast<int32_t>(dinfo.output_scanline);
            for (int i = 0; i < mcu_rows; ++i) {
                y_rows[i] = y_buf.data() +
                            static_cast<size_t>(sl + i) * y_stride;
            }
            for (int i = 0; i < mcu_rows / 2; ++i) {
                cb_rows[i] = cb_buf.data() +
                             static_cast<size_t>(sl / 2 + i) * c_stride;
                cr_rows[i] = cr_buf.data() +
                             static_cast<size_t>(sl / 2 + i) * c_stride;
            }
            JSAMPARRAY planes[3] = {y_rows.data(), cb_rows.data(),
                                    cr_rows.data()};
            jpeg_read_raw_data(&dinfo, planes, mcu_rows);
        }
        jpeg_finish_decompress(&dinfo);
        jpeg_destroy_decompress(&dinfo);
        free(buf);

        /* Repack from libjpeg's padded strides into tight planes. */
        out_y->assign(static_cast<size_t>(w) * h, 0);
        out_cb->assign(static_cast<size_t>(cw) * ch, 0);
        out_cr->assign(static_cast<size_t>(cw) * ch, 0);
        for (int32_t yy = 0; yy < h; ++yy) {
            memcpy(out_y->data() + static_cast<size_t>(yy) * w,
                   y_buf.data() + static_cast<size_t>(yy) * y_stride, w);
        }
        for (int32_t yy = 0; yy < ch; ++yy) {
            memcpy(out_cb->data() + static_cast<size_t>(yy) * cw,
                   cb_buf.data() + static_cast<size_t>(yy) * c_stride, cw);
            memcpy(out_cr->data() + static_cast<size_t>(yy) * cw,
                   cr_buf.data() + static_cast<size_t>(yy) * c_stride, cw);
        }
        *out_cw = cw;
        *out_ch = ch;
    }
    *why = "";
    return true;
}

void run_y4a() {
    struct Colour {
        uint8_t r, g, b;
        const char *name;
    };
    const Colour colours[] = {
        {0, 0, 0, "black"},            {255, 255, 255, "white"},
        {255, 0, 0, "red"},            {0, 255, 0, "green"},
        {0, 0, 255, "blue"},           {255, 255, 0, "yellow"},
        {0, 255, 255, "cyan"},         {255, 0, 255, "magenta"},
        {128, 128, 128, "grey128"},    {1, 1, 1, "near-black"},
        {254, 254, 254, "near-white"}, {200, 30, 90, "crimson"},
        {17, 200, 140, "teal"},        {90, 90, 200, "periwinkle"},
    };
    const int32_t w = 16, h = 16;
    const int32_t cw = 8, ch = 8; /* LITERAL for 16x16 4:2:0 */

    int32_t worst_plane = 0;      /* max |delta| over Y, Cb, Cr */
    int32_t worst_rgb = 0;        /* max |delta| after the inverse */
    const char *worst_colour = "none";
    int examined = 0;
    bool all_ok = true;
    const int total = static_cast<int>(sizeof(colours) / sizeof(colours[0]));

    for (const Colour &c : colours) {
        std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            rgb[i * 3 + 0] = c.r;
            rgb[i * 3 + 1] = c.g;
            rgb[i * 3 + 2] = c.b;
        }

        std::vector<uint8_t> jy, jcb, jcr;
        int32_t got_cw = 0, got_ch = 0;
        const char *why = "";
        if (!libjpeg_roundtrip_planes(rgb.data(), w, h, 100, &jy, &jcb, &jcr,
                                      &got_cw, &got_ch, &why)) {
            printf("  [Y4a-diag] %s: %s\n", c.name, why);
            all_ok = false;
            continue;
        }
        if (got_cw != cw || got_ch != ch) {
            printf("  [Y4a-diag] %s: libjpeg chroma extent %dx%d, expected "
                   "%dx%d\n",
                   c.name, got_cw, got_ch, cw, ch);
            all_ok = false;
            continue;
        }

        /* OUR forward, from the oracle the kernels build their Exprs from. */
        std::vector<uint8_t> yuv;
        std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            rgba[i * 4 + 0] = c.r;
            rgba[i * 4 + 1] = c.g;
            rgba[i * 4 + 2] = c.b;
            rgba[i * 4 + 3] = 255;
        }
        oracle_forward_yuv420(rgba.data(), w, h, &yuv);

        const PlaneSpans spans = plane_spans(w, h);
        const uint8_t *oy = yuv.data();
        const uint8_t *ocb = oy + spans.offset[1];
        const uint8_t *ocr = oy + spans.offset[2];

        int32_t local = 0;
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            const int32_t d = abs(static_cast<int32_t>(oy[i]) -
                                  static_cast<int32_t>(jy[i]));
            if (d > local) local = d;
        }
        for (size_t i = 0; i < static_cast<size_t>(cw) * ch; ++i) {
            const int32_t dcb = abs(static_cast<int32_t>(ocb[i]) -
                                    static_cast<int32_t>(jcb[i]));
            const int32_t dcr = abs(static_cast<int32_t>(ocr[i]) -
                                    static_cast<int32_t>(jcr[i]));
            if (dcb > local) local = dcb;
            if (dcr > local) local = dcr;
        }

        /* The INVERSE, run over LIBJPEG'S OWN planes — data this test did not
         * produce — and checked back against the colour we started from. */
        std::vector<uint8_t> their_packed(spans.total, 0);
        std::copy(jy.begin(), jy.end(), their_packed.begin());
        std::copy(jcb.begin(), jcb.end(), their_packed.begin() + spans.offset[1]);
        std::copy(jcr.begin(), jcr.end(), their_packed.begin() + spans.offset[2]);
        std::vector<uint8_t> restored(static_cast<size_t>(w) * h * 4, 0);
        const int32_t rc =
            ceyx_yuv420_to_rgba8(their_packed.data(), their_packed.size(),
                                 restored.data(), restored.size(), w, h);
        if (rc != 0) {
            printf("  [Y4a-diag] %s: converter rc=%d\n", c.name, rc);
            all_ok = false;
            continue;
        }
        int32_t local_rgb = 0;
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            const int32_t dr = abs(static_cast<int32_t>(restored[i * 4 + 0]) -
                                   static_cast<int32_t>(c.r));
            const int32_t dg = abs(static_cast<int32_t>(restored[i * 4 + 1]) -
                                   static_cast<int32_t>(c.g));
            const int32_t db = abs(static_cast<int32_t>(restored[i * 4 + 2]) -
                                   static_cast<int32_t>(c.b));
            if (dr > local_rgb) local_rgb = dr;
            if (dg > local_rgb) local_rgb = dg;
            if (db > local_rgb) local_rgb = db;
            if (restored[i * 4 + 3] != 255) local_rgb = 999;
        }

        ++examined;
        if (local > worst_plane) {
            worst_plane = local;
            worst_colour = c.name;
        }
        if (local_rgb > worst_rgb) worst_rgb = local_rgb;
    }

    /* PRE-REGISTERED BOUND (t12c-00-prereg.txt §1): max per-channel |delta|
     * <= 8. Applied to BOTH halves — the plane comparison against libjpeg's
     * own output, and the inverse run over libjpeg's planes. A transcription
     * error in any single coefficient moves a saturated channel by >= 25, so
     * 8 separates the two while tolerating the q100 DCT round trip. */
    const int32_t kBound = 8;
    char detail[416];
    snprintf(detail, sizeof(detail),
             "colours=%d/%d PLANE max|delta| vs libjpeg's own Y/Cb/Cr = %d "
             "(PRE-REGISTERED BOUND <=%d) worst_colour=%s | INVERSE over "
             "libjpeg's planes max|delta| vs source colour = %d (<=%d)",
             examined, total, worst_plane, kBound, worst_colour, worst_rgb,
             kBound);
    verdict("Y4a", "synthetic-flat", "libjpeg-plane-oracle",
            all_ok && examined == total && worst_plane <= kBound &&
                worst_rgb <= kBound,
            detail);
}

/* ====================================================================== */
/* Y4b — PER-ARM FIDELITY ON A REAL FRAME                                 */
/*                                                                        */
/* AMENDED 2026-09-20 BY LEAD RULING, and the amendment's own history is  */
/* kept here rather than tidied away, because "the bound was changed after */
/* the number arrived" is exactly the move this campaign exists to catch   */
/* and the only defence is that the change is visible and strictly         */
/* stronger.                                                               */
/*                                                                        */
/* ORIGINALLY: three pre-registered statistical bounds on the round trip   */
/* (mean <= 3.0 per channel, >= 99.0% of pixels within +/-16, max <= 128). */
/* On sigma_sd_quattro_h_23.x3f those measured mean=(1.4929, 2.2640,       */
/* 8.1951), within16=0.85533, max=160 — a clear breach.                    */
/*                                                                         */
/* WHY THE BOUND WAS THE WRONG INSTRUMENT, established mechanically and    */
/* not by argument: the HOST-FORWARD CONTROL below runs the same reference */
/* through the oracle's forward transform on the host, with no GPU         */
/* involved, and reproduces the kernel's figures TO FOUR DECIMAL PLACES,   */
/* with the planes byte-identical (diff_bytes = 0). So the mean bound was  */
/* measuring 4:2:0's information loss on full-colour-per-photosite Foveon  */
/* content — not kernel correctness. The instrument mismeasured the        */
/* subject.                                                                */
/*                                                                         */
/* AMENDED ASSERTION: kernel planes == host-forward-control planes, byte   */
/* for byte. Strictly stronger than the bounds it replaces — it is         */
/* content-independent, cannot be passed by easy content, and it asserts   */
/* the actual subject (the kernel reproduces the ideal 4:2:0 result)       */
/* rather than a proxy for it. The three statistics remain REPORTED as     */
/* diagnostics on every route.                                             */
/*                                                                         */
/* THE ORIGINAL RED IS NOT ERASED. Every route also reports its verdict    */
/* against the bound AS ORIGINALLY WRITTEN, so x3f keeps printing          */
/* FAIL-AS-WRITTEN forever. A superseded assertion stays on the record     */
/* beside the one that replaced it.                                        */
/* ====================================================================== */
void run_y4b(const std::vector<std::pair<std::string, std::string>> &corpus) {
    /* The ORIGINAL pre-registered bounds (t12c-00-prereg.txt §1). Retained
     * and still evaluated — superseded as the ASSERTION, not deleted. */
    const double kMeanBound = 3.0;
    const double kWithin16Bound = 0.990;
    const int32_t kMaxBound = 128;

    for (const auto &entry : corpus) {
        const char *path = entry.first.c_str();
        const char *route = entry.second.c_str();
        SharedRgba &shared_reference = shared_rgba8_default(path);
        const Rgba &reference = shared_reference.rgba;
        /* The host-forward control (below) reads only the rgba8 reference,
         * so it runs on a HostWork thread while the yuv420 decode runs.
         * Converter destinations are not zero-filled: the converter writes
         * all w*h*4 bytes before anything reads them. */
        const size_t restored_bytes =
            static_cast<size_t>(reference.w) * reference.h * 4;
        std::unique_ptr<uint8_t[]> host_restored;
        DeltaStats hs;
        bool host_ok = false;
        HostWork control([&] {
            if (!shared_reference.ok) return;
            const std::vector<uint8_t> &control_yuv =
                shared_host_forward(shared_reference);
            host_restored.reset(new uint8_t[restored_bytes]);
            if (ceyx_yuv420_to_rgba8(control_yuv.data(), control_yuv.size(),
                                     host_restored.get(), restored_bytes,
                                     reference.w, reference.h) == 0) {
                hs = compare_rgb(host_restored.get(), reference.bytes.data(),
                                 static_cast<size_t>(reference.w) * reference.h);
                host_ok = true;
            }
        });
        const SharedYuv &shared_output = shared_yuv420(path);
        control.join();
        const Yuv &yuv = shared_output.yuv;
        char detail[1024];

        if (!shared_reference.ok) {
            snprintf(detail, sizeof(detail), "%s: rgba8 decode failed err=%d",
                     path, shared_reference.err);
            verdict("Y4b", route, host_arm(), false, detail);
            continue;
        }
        if (!shared_output.ok) {
            snprintf(detail, sizeof(detail), "%s: yuv420 decode failed err=%d",
                     path, shared_output.err);
            verdict("Y4b", route, host_arm(), false, detail);
            continue;
        }

        /* HOST-FORWARD CONTROL, and it is what makes a Y4b failure
         * interpretable rather than merely alarming.
         *
         * The bound above can be crossed by two completely different
         * situations: a defect in the KERNEL's forward transform, and content
         * whose chroma detail is simply too fine for 4:2:0 to carry. One
         * number cannot tell them apart, and choosing between them by
         * intuition is how a real defect gets explained away as "that file is
         * just noisy" — or, worse, how a pre-registered bound gets quietly
         * relaxed until it passes.
         *
         * So the same rgba8 reference is pushed through the ORACLE's forward
         * transform on the host and back through the same converter. That is
         * the ideal 4:2:0 loss for THIS EXACT CONTENT, computed without the
         * GPU. Read the two together:
         *   kernel ~= host -> the format's own loss; the kernel agrees with
         *                     the oracle and the excess is the content.
         *   kernel >> host -> the kernel's forward transform diverges, and
         *                     the gap is the size of the defect.
         * Reported on EVERY route, pass or fail, so the comparison is on the
         * record rather than reconstructed after a surprise. The control's
         * conversion and statistics (hs, host_ok) were computed by the
         * HostWork thread above. */
        const std::vector<uint8_t> &host_yuv =
            shared_host_forward(shared_reference);

        /* KERNEL-vs-ORACLE PLANE IDENTITY. Strictly stronger than any bound
         * on the statistics above, and — unlike a bound — completely
         * independent of what the content happens to be: it asks whether the
         * GPU kernel's forward transform produced the SAME BYTES the oracle
         * produces for the same input, rather than whether the round trip
         * came out close enough. A bound can be passed by content that is
         * easy and failed by content that is hard; this cannot. */
        const bool planes_identical =
            host_yuv.size() == yuv.bytes.size() &&
            memcmp(host_yuv.data(), yuv.bytes.data(), yuv.bytes.size()) == 0;

        /* KERNEL round trip. When the kernel planes are byte-identical to the
         * control's and the extents match, the kernel round trip IS the
         * control round trip (same converter, same input bytes), so its
         * statistics are the control's and the second full-frame conversion
         * and comparison would only recompute them. */
        DeltaStats s = hs;
        if (!planes_identical || !host_ok || yuv.w != reference.w ||
            yuv.h != reference.h) {
            /* Zero-filled: on an extent mismatch the converter writes fewer
             * than restored_bytes and compare_rgb still reads them all. */
            std::unique_ptr<uint8_t[]> restored(new uint8_t[restored_bytes]());
            const int32_t rc = ceyx_yuv420_to_rgba8(
                yuv.bytes.data(), yuv.bytes.size(), restored.get(),
                restored_bytes, yuv.w, yuv.h);
            if (rc != 0) {
                snprintf(detail, sizeof(detail), "%s: converter rc=%d", path,
                         rc);
                verdict("Y4b", route, host_arm(), false, detail);
                continue;
            }
            s = compare_rgb(restored.get(), reference.bytes.data(),
                            static_cast<size_t>(reference.w) * reference.h);
        }
        size_t first_plane_diff = 0;
        size_t plane_diff_count = 0;
        if (!planes_identical && host_yuv.size() == yuv.bytes.size()) {
            const ByteDiff diff =
                compare_bytes(host_yuv.data(), yuv.bytes.data(), yuv.bytes.size());
            first_plane_diff = diff.first_diff;
            plane_diff_count = diff.diff_count;
        }

        /* The ORIGINAL pre-registered bound, still evaluated so its verdict
         * stays on the record. NOT the assertion any more — see the amendment
         * note in this case's header. */
        const bool passes_original_bound =
            s.mean[0] <= kMeanBound && s.mean[1] <= kMeanBound &&
            s.mean[2] <= kMeanBound &&
            s.fraction_within_16 >= kWithin16Bound && s.max_abs <= kMaxBound;

        /* THE AMENDED ASSERTION. */
        const bool ok = host_ok && planes_identical;

        snprintf(detail, sizeof(detail),
                 "%s %dx%d ASSERTION kernel_planes==host_forward_control=%d "
                 "(diff_bytes=%zu first@%zu) | diagnostics: KERNEL "
                 "mean=(%.4f,%.4f,%.4f) within16=%.5f max=%d | CONTROL "
                 "mean=(%.4f,%.4f,%.4f) within16=%.5f max=%d ok=%d | "
                 "ORIGINAL PRE-REGISTERED BOUND (mean<=%.1f within16>=%.3f "
                 "max<=%d) -> %s | yuv_hash64=%016" PRIx64,
                 path, yuv.w, yuv.h, planes_identical ? 1 : 0,
                 plane_diff_count, first_plane_diff, s.mean[0], s.mean[1],
                 s.mean[2], s.fraction_within_16, s.max_abs, hs.mean[0],
                 hs.mean[1], hs.mean[2], hs.fraction_within_16, hs.max_abs,
                 host_ok ? 1 : 0, kMeanBound, kWithin16Bound, kMaxBound,
                 passes_original_bound ? "pass-as-written"
                                       : "FAIL-AS-WRITTEN (superseded: the "
                                         "mean bound measured 4:2:0's "
                                         "information loss on "
                                         "full-colour-per-photosite content, "
                                         "not kernel correctness — instrument "
                                         "mismeasured subject; the "
                                         "host-forward control proved kernel "
                                         "== ideal to four decimals with "
                                         "diff_bytes=0)",
                 content_hash64(yuv.bytes.data(), yuv.bytes.size()));
        verdict("Y4b", route, host_arm(), ok, detail);
    }
}

/* ====================================================================== */
/* Y5 — NO FULL-FRAME RGBA SCRATCH ON THE yuv420 PATH                     */
/*                                                                        */
/* READING A ZERO HONESTLY: an unwired counter's 0 is indistinguishable    */
/* from a real one. So the rgba8 POSITIVE CONTROL runs first in the same   */
/* process and must report exactly w*h*4. If it reports 0, this case FAILS */
/* — the counter is unwired and the yuv420 zero is unverifiable. It does   */
/* NOT pass quietly.                                                       */
/*                                                                        */
/* The per-decode reading is thread-local and reset at entry; the          */
/* high-water is process-wide and monotonic. They answer different          */
/* questions and neither substitutes for the other, so both are asserted.  */
/* ====================================================================== */
void run_y5(const char *path, const char *route) {
    uint64_t last = 0, high = 0;
    char detail[448];

    Rgba reference;
    int32_t e1 = 0;
    if (!decode_rgba8_default(path, &reference, &e1, Destination::kPlainHost)) {
        snprintf(detail, sizeof(detail), "%s: rgba8 control decode failed err=%d",
                 path, e1);
        verdict("Y5", route, host_arm(), false, detail);
        return;
    }
    ceyx_debug_stage4_rgba_scratch_counters(&last, &high);
    const uint64_t expect_full =
        static_cast<uint64_t>(reference.w) * reference.h * 4u;
    const bool control_moved = (last == expect_full);
    const uint64_t high_after_rgba = high;

    Yuv yuv;
    int32_t e2 = 0;
    if (!decode_yuv420(path, &yuv, &e2, Destination::kPlainHost)) {
        snprintf(detail, sizeof(detail), "%s: yuv420 decode failed err=%d", path,
                 e2);
        verdict("Y5", route, host_arm(), false, detail);
        return;
    }
    ceyx_debug_stage4_rgba_scratch_counters(&last, &high);
    const bool yuv_zero = (last == 0);
    const bool high_retained = (high == high_after_rgba);

    snprintf(detail, sizeof(detail),
             "%s POSITIVE CONTROL rgba8 last=%llu (expect %llu, moved=%d) | "
             "yuv420 last=%llu (expect 0) high_water=%llu (retained=%d). "
             "The zero is quoted ONLY beside the control.",
             path, (unsigned long long)expect_full,
             (unsigned long long)expect_full, control_moved ? 1 : 0,
             (unsigned long long)last, (unsigned long long)high,
             high_retained ? 1 : 0);
    verdict("Y5", route, host_arm(),
            control_moved && yuv_zero && high_retained, detail);
}

/* ====================================================================== */
/* Y6 — THE DNG ROUTE SERVES yuv420, AND ITS rgba8 PATH IS UNDISTURBED    */
/*                                                                        */
/* AMENDED by T12.7 (user no-divergence ruling 2026-09-20). (b) used to    */
/* assert the T12.5 CARVE-OUT: that a yuv420 request on a DNG file was     */
/* REFUSED with kCeyxErrFormatUnsupportedInBuild. The ruling retired that  */
/* carve-out — the DNG route is the main path for this library's largest   */
/* consumer — so the same case now asserts the opposite fact. Two          */
/* assertions:                                                             */
/*   (a) its rgba8 decode still succeeds and both entries agree byte for    */
/*       byte — the shared-seam regression, the highest blast radius here;  */
/*   (b) a yuv420 request on a DNG file SUCCEEDS, and the descriptor it     */
/*       returns describes the frozen plane layout exactly: bases at        */
/*       0 / w*h / w*h+cw*ch, extents w x h and ceil(w/2) x ceil(h/2), row  */
/*       stride == plane width. The overrun the refusal protected against   */
/*       is now prevented by every destination on this route being sized    */
/*       through ceyx_output_format_byte_count, which is what makes         */
/*       serving it safe; asserting the EXTENTS (not merely err==0) is what */
/*       makes that claim checkable here.                                   */
/* ====================================================================== */
void run_y6() {
    const char *dngs[] = {"image_samples/lossless_dng_sample.dng",
                          "image_samples/lossy_dng_sample.dng"};
    for (const char *path : dngs) {
        Rgba via_format;
        int32_t e1 = 0, e2 = 0;
        char detail[768];
        /* Shared per process: Y11 uses the same default-route decode as its
         * reference. */
        SharedRgba &shared_default = shared_rgba8_default(path);
        const Rgba &via_default = shared_default.rgba;
        e1 = shared_default.err;
        const bool d1 = shared_default.ok;
        /* The format-entry rgba8 decode and the yuv420 decode below are
         * independent default-route decodes (no route flag, no shared entry,
         * no counter read), so they run at the same time, the way an app
         * decodes several files at once; the default-route reference's hash
         * is taken meanwhile. Each result is read after its join(). */
        bool d2 = false;
        std::thread format_decode([&] {
            d2 = decode_rgba8_format(path, &via_format, nullptr, &e2,
                                     Destination::kPlainHost);
        });
        uint64_t default_hash = 0;
        HostWork hash_work([&] {
            if (d1)
                default_hash = content_hash64(via_default.bytes.data(),
                                              via_default.bytes.size());
        });

        /* T12.7: the yuv420 DNG decode must SUCCEED, through the ordinary
         * helper every other case uses (so this asserts the shipped entry,
         * not a bespoke call), and its descriptor must spell the frozen
         * layout. Extents are recomputed here from the oracle rather than
         * copied from the descriptor — a descriptor compared against itself
         * would pass whatever it said. */
        Yuv yuv;
        int32_t e3 = 0;
        const bool yuv_ok = decode_yuv420(path, &yuv, &e3);
        format_decode.join();
        hash_work.join();
        const bool identical =
            d1 && d2 && via_default.bytes.size() == via_format.bytes.size() &&
            memcmp(via_default.bytes.data(), via_format.bytes.data(),
                   via_default.bytes.size()) == 0;
        namespace o = ceyx::yuv420;
        const int32_t cw = yuv_ok ? o::chroma_extent(yuv.w) : 0;
        const int32_t ch = yuv_ok ? o::chroma_extent(yuv.h) : 0;
        const PlaneSpans spans = plane_spans(yuv.w, yuv.h);
        const uint8_t *base = yuv_ok ? yuv.bytes.data() : nullptr;
        const bool size_ok =
            yuv_ok && yuv.bytes.size() == spans.total &&
            yuv.w == via_default.w && yuv.h == via_default.h;
        const bool planes_ok =
            yuv_ok && yuv.planes.plane_base[0] == base &&
            yuv.planes.plane_base[1] == base + spans.offset[1] &&
            yuv.planes.plane_base[2] == base + spans.offset[2] &&
            yuv.planes.plane_width[0] == yuv.w &&
            yuv.planes.plane_height[0] == yuv.h &&
            yuv.planes.plane_width[1] == cw && yuv.planes.plane_width[2] == cw &&
            yuv.planes.plane_height[1] == ch &&
            yuv.planes.plane_height[2] == ch &&
            yuv.planes.plane_row_stride[0] == yuv.planes.plane_width[0] &&
            yuv.planes.plane_row_stride[1] == yuv.planes.plane_width[1] &&
            yuv.planes.plane_row_stride[2] == yuv.planes.plane_width[2];

        snprintf(detail, sizeof(detail),
                 "%s rgba8_ok=%d/%d identical=%d rgba8_hash64=%016" PRIx64
                 " | yuv420 decode ok=%d err=%d %dx%d chroma=%dx%d "
                 "bytes=%zu (expect %zu) size_ok=%d planes_ok=%d "
                 "yuv_hash64=%016" PRIx64,
                 path, d1 ? 1 : 0, d2 ? 1 : 0, identical ? 1 : 0, default_hash,
                 yuv_ok ? 1 : 0, e3, yuv.w, yuv.h, cw, ch, yuv.bytes.size(),
                 spans.total, size_ok ? 1 : 0, planes_ok ? 1 : 0,
                 yuv_ok ? content_hash64(yuv.bytes.data(), yuv.bytes.size()) : 0);
        verdict("Y6", "dng", host_arm(),
                identical && yuv_ok && size_ok && planes_ok, detail);
    }

    /* A SCALED yuv420 request must SUCCEED and must agree byte-for-byte with
     * the host-forward oracle.
     *
     * THIS ASSERTION WAS INVERTED ON 2026-09-20 (T7), and the inversion needs
     * justifying rather than just doing, because "a test failed so the test was
     * changed" is the shape of the worst thing one can do to a suite.
     *
     * As written by T12 this case asserted err != 0 — that a scaled yuv420
     * request REFUSES. That was correct at the time and for exactly one reason,
     * stated in its own message: "a scaled yuv420 archive exists on neither
     * family". The refusal was never desirable behaviour; it was a structural
     * guard truthfully reporting a hole in the kernel set, and this case existed
     * to stop that hole being papered over by a silent crop.
     *
     * The hole is now filled. dng_render_stage4_scaled_preavg_yuv420 exists and
     * is dispatched, so the premise the old assertion rested on is gone —
     * keeping it would mean the capability could never land, and would have the
     * suite assert that every Halcyon preview (yuv420 at max_dim=2800) must
     * fail. What must NOT weaken is the protection against a silent crop, so the
     * replacement does not merely check err == 0: it demands the extents the
     * probe promised AND byte-identity with the same host-forward oracle
     * Y4b/Y11/Y12 use. A crop, a wrong box filter, a wrong orientation
     * permutation, or carry loss in the plane math each break byte-identity.
     * That is strictly stronger than the refusal check it replaces. */
    int32_t w = 0, h = 0;
    int64_t bytes = 0;
    const char *arw = "image_samples/raw_sample.arw";
    const int32_t kScaledDim = 2048;
    const int32_t prc = ceyx_probe_output_size_format(
        arw, kScaledDim, kCeyxOutputFormatYuv420, &w, &h, &bytes);
    char detail[640];
    if (prc != 0) {
        snprintf(detail, sizeof(detail), "scaled probe rc=%d", prc);
        verdict("Y6", "bayer-arw-scaled", host_arm(), false, detail);
    } else {
        std::vector<uint8_t> dst(static_cast<size_t>(bytes), 0);
        DngResult *r = ceyx_decode_into_buffer_format(
            arw, kScaledDim, dst.data(), dst.size(), kCeyxOutputFormatYuv420,
            nullptr);
        const int32_t code = r ? r->error_code : -999;
        const int32_t got_w = r ? r->width : 0;
        const int32_t got_h = r ? r->height : 0;
        if (r) dng_free_result(r);

        /* The reference: the SAME request in rgba8 — i.e. the already-gated
         * pre-average scaled kernel — pushed through the host oracle's forward
         * transform. Both formats come from the same geometry and the same
         * colour body, so byte-identity is the correct expectation here and not
         * a hopeful bound. */
        int32_t rw = 0, rh = 0;
        int64_t rbytes = 0;
        bool ref_ok = false;
        bool identical = false;
        size_t diff_bytes = 0;
        size_t first_diff = 0;
        if (code == 0 &&
            ceyx_probe_output_size_format(arw, kScaledDim,
                                          kCeyxOutputFormatRgba8, &rw, &rh,
                                          &rbytes) == 0 &&
            rw == w && rh == h) {
            std::vector<uint8_t> rgba(static_cast<size_t>(rbytes), 0);
            DngResult *rr = ceyx_decode_into_buffer_format(
                arw, kScaledDim, rgba.data(), rgba.size(),
                kCeyxOutputFormatRgba8, nullptr);
            const bool rok = (rr != nullptr && rr->error_code == 0);
            if (rr) dng_free_result(rr);
            if (rok) {
                std::vector<uint8_t> host_yuv;
                oracle_forward_yuv420(rgba.data(), rw, rh, &host_yuv);
                ref_ok = true;
                if (host_yuv.size() == dst.size()) {
                    for (size_t i = 0; i < dst.size(); ++i) {
                        if (host_yuv[i] != dst[i]) {
                            if (diff_bytes == 0) first_diff = i;
                            ++diff_bytes;
                        }
                    }
                    identical = (diff_bytes == 0);
                } else {
                    diff_bytes = static_cast<size_t>(-1);  // size mismatch
                }
            }
        }

        const bool ok =
            (code == 0) && (got_w == w) && (got_h == h) && ref_ok && identical;
        snprintf(detail, sizeof(detail),
                 "scaled yuv420 request %dx%d -> err=%d got=%dx%d bytes=%lld | "
                 "ASSERTION kernel_planes==host_forward_control=%d (ref_ok=%d "
                 "diff_bytes=%zu first@%zu) | T7: a scaled yuv420 archive NOW "
                 "EXISTS on the non-split family "
                 "(dng_render_stage4_scaled_preavg_yuv420), so this must "
                 "SUCCEED and match the oracle byte-for-byte; the pre-T7 "
                 "assertion required err!=0 because no such archive existed",
                 w, h, code, got_w, got_h, (long long)bytes, identical ? 1 : 0,
                 ref_ok ? 1 : 0, diff_bytes, first_diff);
        verdict("Y6", "bayer-arw-scaled", host_arm(), ok, detail);
    }
}

/* ====================================================================== */
/* Y11 — THE HOST-SOURCE STAGE-4 FALLBACK, yuv420 (T12.7)                 */
/*                                                                        */
/* WHY THIS CASE EXISTS, recorded so it is not deleted as redundant: the   */
/* DNG route has TWO Stage-4 entries. The pipeline tries the device-handoff */
/* runner first and falls back to the HOST-SOURCE runner when that is not  */
/* applicable or fails. Every other case here exercises only the first.    */
/* T12.7 added the yuv420 arm to BOTH, and a mutation planted in the       */
/* host-source arm left the whole suite green — proving that arm was       */
/* written but never executed. Unexercised fallback code first runs in     */
/* production, on a real photo, the day a device handoff fails; that is    */
/* the worst possible place to discover it.                                */
/*                                                                        */
/* The route is selected the way production selects it — by the pipeline's */
/* own env-loaded route config, re-read on every decode — not by a test    */
/* hook, so this drives the real fallback rather than a simulation of it.  */
/* Assertion: three-plane byte equality with the host-forward            */
/* control. The env is restored on every exit path; a leaked flag would    */
/* silently re-route every later case in this process.                     */
/* ====================================================================== */
void run_y11() {
    const char *path = "image_samples/lossless_dng_sample.dng";
    char detail[768];

    /* The reference is the DEFAULT-route rgba8 decode of the sample and its
     * host-forward control, both shared per process (the host-source route
     * produces byte-identical rgba8 for this sample, so the control is the
     * same, and the shared decode is paid once per process). They are taken
     * BEFORE the route override below, which applies to the yuv420 decode
     * under test only. */
    SharedRgba &shared_reference = shared_rgba8_default(path);
    const Rgba &reference = shared_reference.rgba;
    if (!shared_reference.ok) {
        snprintf(detail, sizeof(detail),
                 "%s: rgba8 reference decode failed err=%d", path,
                 shared_reference.err);
        verdict("Y11", "dng-hostsrc-fallback", host_arm(), false, detail);
        return;
    }
    /* The host-forward control is built on a HostWork thread while the
     * host-source decode runs; it reads only the shared reference. */
    HostWork control([&] { shared_host_forward(shared_reference); });

    /* RAII: the three route flags are cleared on EVERY exit path below,
     * including the early returns. */
    struct RouteOverride {
        RouteOverride() {
            test_env::set("DNG_FUSED_DEMOSAIC_WARP", "0");
            test_env::set("DNG_STAGE3_STAGE4_DEVICE_HANDOFF", "0");
            test_env::set("DNG_STAGE2_STAGE4_DEVICE_HANDOFF", "0");
        }
        ~RouteOverride() {
            test_env::unset("DNG_FUSED_DEMOSAIC_WARP");
            test_env::unset("DNG_STAGE3_STAGE4_DEVICE_HANDOFF");
            test_env::unset("DNG_STAGE2_STAGE4_DEVICE_HANDOFF");
        }
    } route_override;

    Yuv yuv;
    int32_t e2 = 0;
    if (!decode_yuv420(path, &yuv, &e2)) {
        snprintf(detail, sizeof(detail),
                 "%s: yuv420 decode failed err=%d on the host-source route",
                 path, e2);
        verdict("Y11", "dng-hostsrc-fallback", host_arm(), false, detail);
        return;
    }
    if (yuv.w != reference.w || yuv.h != reference.h) {
        snprintf(detail, sizeof(detail),
                 "%s: extent mismatch rgba8=%dx%d yuv420=%dx%d", path,
                 reference.w, reference.h, yuv.w, yuv.h);
        verdict("Y11", "dng-hostsrc-fallback", host_arm(), false, detail);
        return;
    }

    control.join();
    const std::vector<uint8_t> &host_yuv = shared_host_forward(shared_reference);

    size_t plane_diff_count = 0;
    size_t first_plane_diff = 0;
    bool planes_identical = (host_yuv.size() == yuv.bytes.size());
    if (planes_identical &&
        memcmp(host_yuv.data(), yuv.bytes.data(), host_yuv.size()) != 0) {
        for (size_t i = 0; i < host_yuv.size(); ++i) {
            if (host_yuv[i] != yuv.bytes[i]) {
                if (plane_diff_count == 0) first_plane_diff = i;
                ++plane_diff_count;
            }
        }
        planes_identical = (plane_diff_count == 0);
    }

    snprintf(detail, sizeof(detail),
             "%s %dx%d HOST-SOURCE Stage-4 route (device handoff + fusion "
             "disabled via the pipeline's own route config) ASSERTION "
             "kernel_planes==host_forward_control=%d (diff_bytes=%zu "
             "first@%zu) sizes=%zu/%zu yuv_hash64=%016" PRIx64,
             path, reference.w, reference.h, planes_identical ? 1 : 0,
             plane_diff_count, first_plane_diff, yuv.bytes.size(),
             host_yuv.size(), content_hash64(yuv.bytes.data(), yuv.bytes.size()));
    verdict("Y11", "dng-hostsrc-fallback", host_arm(), planes_identical,
            detail);
}

/* ====================================================================== */
/* Y7 — CROSS-ARM AGREEMENT (T12.6: arm A has landed, this is now REAL)   */
/*                                                                        */
/* Arm A is the fused Bayer demosaic+render kernel writing yuv420 planes;  */
/* arm B is raw_bayer_demosaic -> Stage-4 -> yuv420 planes. Both are       */
/* driven here on the SAME file, in the SAME process, on the SAME backend, */
/* so a disagreement can only come from the kernels.                       */
/*                                                                        */
/* THE BOUND IS PRE-REGISTERED, in native/tests/tmp/t126-00-y7-prereg.txt, */
/* written before the new kernel produced a single byte. ONE CLAUSE (B5',  */
/* the differing-byte fraction) was added AFTER a mutation defeated the    */
/* original max-only bound; that amendment, and the fact that it was       */
/* authored with the numbers already in hand, is disclosed in full in the  */
/* prereg file's AMENDMENT A1 section. It is a tightening, never a         */
/* widening. Byte equality is                                             */
/* deliberately NOT the assertion: arm A reads the demosaic inline while   */
/* arm B reads it back out of a materialised uint16 Stage-3 buffer, and    */
/* the fused kernel's rgba8 route already carries a recorded, closed       */
/* 1-LSB cross-kernel residue against the two-stage route. If a number     */
/* here exceeds the bound: STOP AND REPORT. Do not widen the bound and do  */
/* not add a guard — that is the evidenced-exception path and it is a user */
/* ruling, not a team judgement.                                           */
/*                                                                        */
/* B0 IS THE CASE'S OWN ANTI-FALSE-GREEN CHECK. Without it, a build where  */
/* fusion silently never engages runs the SAME two-stage decode twice and  */
/* reports a perfect zero diff — the most convincing possible green over   */
/* the exact defect this case exists to catch. The pipeline's fused        */
/* dispatch counter must move by exactly 1 on arm A and exactly 0 on arm   */
/* B.                                                                      */
/*                                                                        */
/* Arm B is reached through the pipeline's own env-loaded route flag,      */
/* re-read per decode, exactly as Y11 reaches the DNG host-source arm —    */
/* not through a test hook. The env is cleared on every exit path.         */
/*                                                                        */
/* Cross-BACKEND agreement (Metal vs Vulkan) remains a different claim,    */
/* delivered by the on-device artifact running this same binary.           */
/* ====================================================================== */
void run_y7() {
    const char *path = "image_samples/raw_sample.arw";
    char detail[1024];

    /* RAII: the route flag is cleared on EVERY exit path below. A leaked
     * flag would silently de-fuse every later case in this process. */
    struct FusionOff {
        FusionOff() { test_env::set("DNG_RAW_FUSED_BAYER_RENDER", "0"); }
        ~FusionOff() { test_env::unset("DNG_RAW_FUSED_BAYER_RENDER"); }
    };

    /* Arm A: the shared default-route decode, its counter delta taken
     * around that decode alone. */
    const SharedYuv &arm_a = shared_yuv420(path);
    const Yuv &fused = arm_a.yuv;
    Yuv two_stage;
    const int32_t e_a = arm_a.err;
    int32_t e_b = 0;
    const bool ok_a = arm_a.ok;
    bool ok_b = false;
    const uint64_t c1 = raw_fused_bayer_render_count();
    uint64_t c2 = c1;
    {
        FusionOff off;
        ok_b = decode_yuv420(path, &two_stage, &e_b);
        c2 = raw_fused_bayer_render_count();
    }

    if (!ok_a || !ok_b) {
        snprintf(detail, sizeof(detail),
                 "%s: decode failed armA_ok=%d err=%d armB_ok=%d err=%d", path,
                 ok_a ? 1 : 0, e_a, ok_b ? 1 : 0, e_b);
        verdict("Y7", "bayer-arw", "A-fused-vs-B-two-stage", false, detail);
        return;
    }

    /* B0 — the arm-A decode really fused, and the arm-B decode really did
     * not. */
    const uint64_t fused_delta_a = arm_a.deltas.bayer;
    const uint64_t fused_delta_b = c2 - c1;
    const bool b0 = (fused_delta_a == 1u) && (fused_delta_b == 0u);

    /* B1 — sizes, extents and the full plane descriptor agree exactly. */
    const bool b1 =
        fused.w == two_stage.w && fused.h == two_stage.h &&
        fused.bytes.size() == two_stage.bytes.size() &&
        fused.planes.plane_width[0] == two_stage.planes.plane_width[0] &&
        fused.planes.plane_width[1] == two_stage.planes.plane_width[1] &&
        fused.planes.plane_width[2] == two_stage.planes.plane_width[2] &&
        fused.planes.plane_height[0] == two_stage.planes.plane_height[0] &&
        fused.planes.plane_height[1] == two_stage.planes.plane_height[1] &&
        fused.planes.plane_height[2] == two_stage.planes.plane_height[2] &&
        fused.planes.plane_row_stride[0] ==
            two_stage.planes.plane_row_stride[0] &&
        fused.planes.plane_row_stride[1] ==
            two_stage.planes.plane_row_stride[1] &&
        fused.planes.plane_row_stride[2] ==
            two_stage.planes.plane_row_stride[2];

    /* B2/B3/B4 — per-plane max |delta| <= 1. Plane spans are computed from
     * the LITERAL geometry the descriptor reports, so a descriptor defect
     * cannot fold two planes into one comparison. */
    int32_t max_abs[3] = {0, 0, 0};
    size_t diff_count[3] = {0, 0, 0};
    size_t plane_bytes[3] = {0, 0, 0};
    bool spans_ok = b1;
    if (spans_ok) {
        size_t offset = 0;
        for (int p = 0; p < 3; ++p) {
            plane_bytes[p] =
                static_cast<size_t>(fused.planes.plane_width[p]) *
                static_cast<size_t>(fused.planes.plane_height[p]);
            if (offset + plane_bytes[p] > fused.bytes.size()) {
                spans_ok = false;
                break;
            }
            const ByteDiff diff = compare_bytes(fused.bytes.data() + offset,
                                                two_stage.bytes.data() + offset,
                                                plane_bytes[p]);
            max_abs[p] = diff.max_abs;
            diff_count[p] = diff.diff_count;
            if (p < 2) offset = plane_spans(fused.planes.plane_width[0],
                                            fused.planes.plane_height[0]).offset[p + 1];
        }
    }

    const bool b2 = spans_ok && max_abs[0] <= 1;
    const bool b3 = spans_ok && max_abs[1] <= 1;
    const bool b4 = spans_ok && max_abs[2] <= 1;
    /* B5' (prereg AMENDMENT A1, disclosed there in full): the differing-byte
     * FRACTION is a pass condition, not a report. It was a report until
     * mutation M2 was run: a deliberate +1 bias on ONE channel of ONE arm
     * moved 17.5-49.9% of every plane while keeping max|delta| at 1, so the
     * max-only bound was green over a planted cross-arm divergence. 1% is a
     * coarse tripwire sized ~3000x above the only measured honest residue
     * (32/11198070 on Vulkan luma) and ~17x below that mutant. Exceeding it is
     * STOP-AND-REPORT; it must not be raised to accommodate a result. */
    bool b5 = spans_ok;
    double diff_fraction[3] = {0.0, 0.0, 0.0};
    for (int p = 0; p < 3 && spans_ok; ++p) {
        if (plane_bytes[p] == 0) {
            b5 = false;
            break;
        }
        diff_fraction[p] = static_cast<double>(diff_count[p]) /
                           static_cast<double>(plane_bytes[p]);
        if (diff_fraction[p] > 0.01) b5 = false;
    }
    const bool ok = b0 && b1 && b2 && b3 && b4 && b5;

    snprintf(detail, sizeof(detail),
             "%s %dx%d B0 fused_delta=[A:%llu expect 1, B:%llu expect 0]=%d "
             "B1 sizes/descriptor=%d spans=%d "
             "max_abs=[Y:%d Cb:%d Cr:%d] bound=1 "
             "B5' diff_fraction=[Y:%.6f Cb:%.6f Cr:%.6f] bound=0.01 pass=%d "
             "diff_bytes=[Y:%zu/%zu Cb:%zu/%zu Cr:%zu/%zu] "
             "fusedA_hash64=%016" PRIx64 " twostageB_hash64=%016" PRIx64
             " prereg=native/tests/tmp/t126-00-y7-prereg.txt",
             path, fused.w, fused.h,
             static_cast<unsigned long long>(fused_delta_a),
             static_cast<unsigned long long>(fused_delta_b), b0 ? 1 : 0,
             b1 ? 1 : 0, spans_ok ? 1 : 0, max_abs[0], max_abs[1], max_abs[2],
             diff_fraction[0], diff_fraction[1], diff_fraction[2], b5 ? 1 : 0,
             diff_count[0], plane_bytes[0], diff_count[1], plane_bytes[1],
             diff_count[2], plane_bytes[2],
             content_hash64(fused.bytes.data(), fused.bytes.size()),
             content_hash64(two_stage.bytes.data(), two_stage.bytes.size()));
    verdict("Y7", "bayer-arw", "A-fused-vs-B-two-stage", ok, detail);
}

/* ====================================================================== */
/* Y13 — X-TRANS FUSED A/B (route xtrans-raf). Y7's body and bounds        */
/* verbatim on the X-Trans RAF sample; counter is the X-Trans fused one.   */
/* ====================================================================== */
void run_y13() {
    const char *path = "image_samples/raw_corpus/fuji_xt3.raf";
    char detail[1024];

    /* RAII: the route flag is cleared on EVERY exit path below. A leaked
     * flag would silently de-fuse every later case in this process. */
    struct XTransFusionOff {
        XTransFusionOff() { test_env::set("DNG_RAW_FUSED_XTRANS_RENDER", "0"); }
        ~XTransFusionOff() { test_env::unset("DNG_RAW_FUSED_XTRANS_RENDER"); }
    };

    /* Arm A: the shared default-route decode, its counter delta taken
     * around that decode alone. */
    const SharedYuv &arm_a = shared_yuv420(path);
    const Yuv &fused = arm_a.yuv;
    Yuv two_stage;
    const int32_t e_a = arm_a.err;
    int32_t e_b = 0;
    const bool ok_a = arm_a.ok;
    const uint64_t c1 = raw_fused_xtrans_render_count();
    bool ok_b = false;
    uint64_t c2 = c1;
    {
        XTransFusionOff off;
        ok_b = decode_yuv420(path, &two_stage, &e_b);
        c2 = raw_fused_xtrans_render_count();
    }

    if (!ok_a || !ok_b) {
        snprintf(detail, sizeof(detail),
                 "%s: decode failed armA_ok=%d err=%d armB_ok=%d err=%d", path,
                 ok_a ? 1 : 0, e_a, ok_b ? 1 : 0, e_b);
        verdict("Y13", "xtrans-raf", "A-fused-vs-B-two-stage", false, detail);
        return;
    }

    /* B0 — the arm-A decode really fused, and the arm-B decode really did
     * not. */
    const uint64_t fused_delta_a = arm_a.deltas.xtrans;
    const uint64_t fused_delta_b = c2 - c1;
    const bool b0 = (fused_delta_a == 1u) && (fused_delta_b == 0u);

    /* B1 — sizes, extents and the full plane descriptor agree exactly. */
    const bool b1 =
        fused.w == two_stage.w && fused.h == two_stage.h &&
        fused.bytes.size() == two_stage.bytes.size() &&
        fused.planes.plane_width[0] == two_stage.planes.plane_width[0] &&
        fused.planes.plane_width[1] == two_stage.planes.plane_width[1] &&
        fused.planes.plane_width[2] == two_stage.planes.plane_width[2] &&
        fused.planes.plane_height[0] == two_stage.planes.plane_height[0] &&
        fused.planes.plane_height[1] == two_stage.planes.plane_height[1] &&
        fused.planes.plane_height[2] == two_stage.planes.plane_height[2] &&
        fused.planes.plane_row_stride[0] ==
            two_stage.planes.plane_row_stride[0] &&
        fused.planes.plane_row_stride[1] ==
            two_stage.planes.plane_row_stride[1] &&
        fused.planes.plane_row_stride[2] ==
            two_stage.planes.plane_row_stride[2];

    /* B2/B3/B4 — per-plane max |delta| <= 1. Plane spans are computed from
     * the LITERAL geometry the descriptor reports, so a descriptor defect
     * cannot fold two planes into one comparison. */
    int32_t max_abs[3] = {0, 0, 0};
    size_t diff_count[3] = {0, 0, 0};
    size_t plane_bytes[3] = {0, 0, 0};
    bool spans_ok = b1;
    if (spans_ok) {
        size_t offset = 0;
        for (int p = 0; p < 3; ++p) {
            plane_bytes[p] =
                static_cast<size_t>(fused.planes.plane_width[p]) *
                static_cast<size_t>(fused.planes.plane_height[p]);
            if (offset + plane_bytes[p] > fused.bytes.size()) {
                spans_ok = false;
                break;
            }
            const ByteDiff diff = compare_bytes(fused.bytes.data() + offset,
                                                two_stage.bytes.data() + offset,
                                                plane_bytes[p]);
            max_abs[p] = diff.max_abs;
            diff_count[p] = diff.diff_count;
            if (p < 2) offset = plane_spans(fused.planes.plane_width[0],
                                            fused.planes.plane_height[0]).offset[p + 1];
        }
    }

    const bool b2 = spans_ok && max_abs[0] <= 1;
    const bool b3 = spans_ok && max_abs[1] <= 1;
    const bool b4 = spans_ok && max_abs[2] <= 1;
    /* B5' (prereg AMENDMENT A1, disclosed there in full): the differing-byte
     * FRACTION is a pass condition, not a report. It was a report until
     * mutation M2 was run: a deliberate +1 bias on ONE channel of ONE arm
     * moved 17.5-49.9% of every plane while keeping max|delta| at 1, so the
     * max-only bound was green over a planted cross-arm divergence. 1% is a
     * coarse tripwire sized ~3000x above the only measured honest residue
     * (32/11198070 on Vulkan luma) and ~17x below that mutant. Exceeding it is
     * STOP-AND-REPORT; it must not be raised to accommodate a result. */
    bool b5 = spans_ok;
    double diff_fraction[3] = {0.0, 0.0, 0.0};
    for (int p = 0; p < 3 && spans_ok; ++p) {
        if (plane_bytes[p] == 0) {
            b5 = false;
            break;
        }
        diff_fraction[p] = static_cast<double>(diff_count[p]) /
                           static_cast<double>(plane_bytes[p]);
        if (diff_fraction[p] > 0.01) b5 = false;
    }
    const bool ok = b0 && b1 && b2 && b3 && b4 && b5;

    snprintf(detail, sizeof(detail),
             "%s %dx%d B0 fused_delta=[A:%llu expect 1, B:%llu expect 0]=%d "
             "B1 sizes/descriptor=%d spans=%d "
             "max_abs=[Y:%d Cb:%d Cr:%d] bound=1 "
             "B5' diff_fraction=[Y:%.6f Cb:%.6f Cr:%.6f] bound=0.01 pass=%d "
             "diff_bytes=[Y:%zu/%zu Cb:%zu/%zu Cr:%zu/%zu] "
             "fusedA_hash64=%016" PRIx64 " twostageB_hash64=%016" PRIx64
             " prereg=docs/logs/2026-10-02/plan-xtrans-fusion.md#XT-5",
             path, fused.w, fused.h,
             static_cast<unsigned long long>(fused_delta_a),
             static_cast<unsigned long long>(fused_delta_b), b0 ? 1 : 0,
             b1 ? 1 : 0, spans_ok ? 1 : 0, max_abs[0], max_abs[1], max_abs[2],
             diff_fraction[0], diff_fraction[1], diff_fraction[2], b5 ? 1 : 0,
             diff_count[0], plane_bytes[0], diff_count[1], plane_bytes[1],
             diff_count[2], plane_bytes[2],
             content_hash64(fused.bytes.data(), fused.bytes.size()),
             content_hash64(two_stage.bytes.data(), two_stage.bytes.size()));
    verdict("Y13", "xtrans-raf", "A-fused-vs-B-two-stage", ok, detail);
}

/* ====================================================================== */
/* Y14 — LINEAR-RGB (X3F) CROSS-ARM AGREEMENT (Foveon fusion, 2026-10-02)  */
/*                                                                        */
/* Y7's design applied to the linear-RGB route: arm A = fused normalize+   */
/* render yuv420 entry, arm B = raw_linear_rgb_normalize + two-stage      */
/* Stage-4 yuv420, selected by DNG_RAW_FUSED_LINEAR_RGB_RENDER=0 on the    */
/* same file in one process. Same pass bounds as Y7 (B0..B5'). The fused  */
/* seam reproduces the two-stage arithmetic exactly, so Metal is expected  */
/* to be byte-identical; byte_identical= is reported, not asserted, so the */
/* Vulkan run reports any residue instead of hiding it behind a red.       */
/* ====================================================================== */
void run_y14() {
    const char *path = "image_samples/raw_corpus/sigma_sd_quattro_h_23.x3f";
    char detail[1024];

    struct LinearRgbFusionOff {
        LinearRgbFusionOff() { test_env::set("DNG_RAW_FUSED_LINEAR_RGB_RENDER", "0"); }
        ~LinearRgbFusionOff() { test_env::unset("DNG_RAW_FUSED_LINEAR_RGB_RENDER"); }
    };

    /* Arm A: the shared default-route decode, its counter delta taken
     * around that decode alone. */
    const SharedYuv &arm_a = shared_yuv420(path);
    const Yuv &fused = arm_a.yuv;
    Yuv two_stage;
    const int32_t e_a = arm_a.err;
    int32_t e_b = 0;
    const bool ok_a = arm_a.ok;
    const uint64_t c1 = raw_fused_linear_rgb_render_count();
    bool ok_b = false;
    uint64_t c2 = c1;
    {
        LinearRgbFusionOff off;
        ok_b = decode_yuv420(path, &two_stage, &e_b);
        c2 = raw_fused_linear_rgb_render_count();
    }
    if (!ok_a || !ok_b) {
        snprintf(detail, sizeof(detail),
                 "%s: decode failed armA_ok=%d err=%d armB_ok=%d err=%d", path,
                 ok_a ? 1 : 0, e_a, ok_b ? 1 : 0, e_b);
        verdict("Y14", "linearrgb-x3f", "A-fused-vs-B-two-stage", false, detail);
        return;
    }

    const uint64_t fused_delta_a = arm_a.deltas.linear_rgb;
    const uint64_t fused_delta_b = c2 - c1;
    const bool b0 = (fused_delta_a == 1u) && (fused_delta_b == 0u);

    bool b1 = fused.w == two_stage.w && fused.h == two_stage.h &&
              fused.bytes.size() == two_stage.bytes.size();
    for (int p = 0; p < 3; ++p) {
        b1 = b1 &&
             fused.planes.plane_width[p] == two_stage.planes.plane_width[p] &&
             fused.planes.plane_height[p] == two_stage.planes.plane_height[p] &&
             fused.planes.plane_row_stride[p] ==
                 two_stage.planes.plane_row_stride[p];
    }

    int32_t max_abs[3] = {0, 0, 0};
    size_t diff_count[3] = {0, 0, 0};
    size_t plane_bytes[3] = {0, 0, 0};
    bool spans_ok = b1;
    size_t offset = 0;
    for (int p = 0; p < 3 && spans_ok; ++p) {
        plane_bytes[p] = static_cast<size_t>(fused.planes.plane_width[p]) *
                         static_cast<size_t>(fused.planes.plane_height[p]);
        if (plane_bytes[p] == 0 || offset + plane_bytes[p] > fused.bytes.size()) {
            spans_ok = false;
            break;
        }
        const ByteDiff diff = compare_bytes(fused.bytes.data() + offset,
                                            two_stage.bytes.data() + offset,
                                            plane_bytes[p]);
        max_abs[p] = diff.max_abs;
        diff_count[p] = diff.diff_count;
        if (p < 2) offset = plane_spans(fused.planes.plane_width[0],
                                        fused.planes.plane_height[0]).offset[p + 1];
    }
    double diff_fraction[3] = {0.0, 0.0, 0.0};
    bool bounds_ok = spans_ok;
    for (int p = 0; p < 3 && spans_ok; ++p) {
        diff_fraction[p] = static_cast<double>(diff_count[p]) /
                           static_cast<double>(plane_bytes[p]);
        if (max_abs[p] > 1 || diff_fraction[p] > 0.01) bounds_ok = false;
    }
    const bool byte_identical =
        spans_ok && diff_count[0] == 0 && diff_count[1] == 0 && diff_count[2] == 0;
    const bool ok = b0 && b1 && bounds_ok;

    snprintf(detail, sizeof(detail),
             "%s %dx%d B0 fused_delta=[A:%llu expect 1, B:%llu expect 0]=%d "
             "B1 sizes/descriptor=%d spans=%d max_abs=[Y:%d Cb:%d Cr:%d] bound=1 "
             "diff_fraction=[Y:%.6f Cb:%.6f Cr:%.6f] bound=0.01 "
             "byte_identical=%d fusedA_hash64=%016" PRIx64
             " twostageB_hash64=%016" PRIx64
             " prereg=tmp/verify/foveon-fused/prereg-f5.txt",
             path, fused.w, fused.h,
             static_cast<unsigned long long>(fused_delta_a),
             static_cast<unsigned long long>(fused_delta_b), b0 ? 1 : 0,
             b1 ? 1 : 0, spans_ok ? 1 : 0, max_abs[0], max_abs[1], max_abs[2],
             diff_fraction[0], diff_fraction[1], diff_fraction[2],
             byte_identical ? 1 : 0,
             content_hash64(fused.bytes.data(), fused.bytes.size()),
             content_hash64(two_stage.bytes.data(), two_stage.bytes.size()));
    verdict("Y14", "linearrgb-x3f", "A-fused-vs-B-two-stage", ok, detail);
}

/* ====================================================================== */
/* Y8 — ROUTE COVERAGE                                                    */
/*                                                                        */
/* A partial format thread is indistinguishable from a working one on any  */
/* single-route test, so at least one NON-DEFAULT route must decode in     */
/* yuv420 and be validated by Y2's sizing and Y4b's fidelity bound. The    */
/* three Stage-4-class call sites are Bayer, X-Trans and linear-RGB        */
/* (raw_gpu_pipeline.cpp:712 / :978 / :1234); this case reaches the two    */
/* that are not the default decode entry's site.                          */
/* ====================================================================== */
void run_y8() {
    struct R {
        const char *path;
        const char *route;
        int32_t w, h;
        int64_t expect_bytes; /* literal */
    };
    const R rows[] = {
        {"image_samples/raw_corpus/fuji_xt3.raf", "xtrans-raf", 6246, 4170,
         39069184},
        {"image_samples/raw_corpus/sigma_sd_quattro_h_23.x3f", "linearrgb-x3f",
         6208, 4160, 38737920},
    };
    for (const R &r : rows) {
        const SharedYuv &shared = shared_yuv420(r.path);
        const Yuv &yuv = shared.yuv;
        char detail[448];
        if (!shared.ok) {
            snprintf(detail, sizeof(detail), "%s: yuv420 decode failed err=%d",
                     r.path, shared.err);
            verdict("Y8", r.route, host_arm(), false, detail);
            continue;
        }
        const bool sized =
            yuv.w == r.w && yuv.h == r.h &&
            yuv.bytes.size() == static_cast<size_t>(r.expect_bytes);
        /* The descriptor must also be populated on a non-default route — a
         * thread that reached the kernel but not the descriptor would
         * otherwise look identical to a working one. */
        const bool described =
            yuv.planes.plane_base[0] == yuv.bytes.data() &&
            yuv.planes.plane_width[0] == r.w &&
            yuv.planes.plane_height[0] == r.h;
        snprintf(detail, sizeof(detail),
                 "%s %dx%d bytes=%zu (expect %" PRId64
                 ") sized=%d described=%d yuv_hash64=%016" PRIx64,
                 r.path, yuv.w, yuv.h, yuv.bytes.size(), r.expect_bytes,
                 sized ? 1 : 0, described ? 1 : 0,
                 content_hash64(yuv.bytes.data(), yuv.bytes.size()));
        verdict("Y8", r.route, host_arm(), sized && described, detail);
    }
}

/* ====================================================================== */
/* Y9 — LAYOUT: TIGHT ROWS AND ALIGNED PLANES ARE ASSERTED, NEVER ASSUMED */
/*                                                                        */
/* Every expected value below is a LITERAL for the case's fixed            */
/* dimensions. Recomputing them with the same expression the code under    */
/* test used would be tautological and would pass on a broken              */
/* implementation (T12.0.1 obligation 1). Halide packs tightly by default, */
/* and a default is not a guarantee.                                       */
/*                                                                        */
/* Why this matters more than it looks: the byte-count formula is correct  */
/* ONLY under tight rows. A padded row makes the formula UNDER-count, and  */
/* an under-count is a heap overrun, not a miscount.                       */
/* ====================================================================== */
void run_y9() {
    /* raw_sample.arw is 6024 x 4024. Hand-computed (align = round up to
     * 256 bytes):
     *   luma bytes   = 6024 * 4024                  = 24240576
     *   chroma w/h   = 3012 / 2012
     *   chroma bytes = 3012 * 2012                  = 6060144
     *   Cb offset    = align(24240576)              = 24240640
     *   Cr offset    = align(24240640 + 6060144)    = 30300928
     *   total        = align(30300928 + 6060144)    = 36361216
     */
    const int32_t kW = 6024, kH = 4024;
    const int32_t kCw = 3012, kCh = 2012;
    const size_t kCbOffset = 24240640u;
    const size_t kCrOffset = 30300928u;
    const size_t kTotal = 36361216u;

    const SharedYuv &shared = shared_yuv420("image_samples/raw_sample.arw");
    const Yuv &yuv = shared.yuv;
    char detail[1024];
    if (!shared.ok) {
        snprintf(detail, sizeof(detail), "yuv420 decode failed err=%d",
                 shared.err);
        verdict("Y9", "bayer-arw", host_arm(), false, detail);
        return;
    }

    const uint8_t *base = yuv.bytes.data();
    const bool extents_ok = (yuv.w == kW && yuv.h == kH);
    const bool total_ok = (yuv.bytes.size() == kTotal);
    const bool bases_ok = yuv.planes.plane_base[0] == base &&
                          yuv.planes.plane_base[1] == base + kCbOffset &&
                          yuv.planes.plane_base[2] == base + kCrOffset;
    const bool widths_ok = yuv.planes.plane_width[0] == kW &&
                           yuv.planes.plane_width[1] == kCw &&
                           yuv.planes.plane_width[2] == kCw;
    const bool heights_ok = yuv.planes.plane_height[0] == kH &&
                            yuv.planes.plane_height[1] == kCh &&
                            yuv.planes.plane_height[2] == kCh;
    /* Row stride EQUALS plane width — the contract, not an observation of
     * what Halide happened to produce. */
    const bool strides_ok = yuv.planes.plane_row_stride[0] == kW &&
                            yuv.planes.plane_row_stride[1] == kCw &&
                            yuv.planes.plane_row_stride[2] == kCw;
    const bool struct_size_ok =
        yuv.planes.struct_size == sizeof(CeyxYuv420PlaneDescriptor);

    snprintf(detail, sizeof(detail),
             "%dx%d total=%zu(expect %zu) cb_off=%zu(expect %zu) "
             "cr_off=%zu(expect %zu) w=[%d,%d,%d] h=[%d,%d,%d] "
             "stride=[%d,%d,%d] extents=%d bases=%d strides=%d ss=%d",
             yuv.w, yuv.h, yuv.bytes.size(), kTotal,
             static_cast<size_t>(yuv.planes.plane_base[1] - base), kCbOffset,
             static_cast<size_t>(yuv.planes.plane_base[2] - base), kCrOffset,
             yuv.planes.plane_width[0], yuv.planes.plane_width[1],
             yuv.planes.plane_width[2], yuv.planes.plane_height[0],
             yuv.planes.plane_height[1], yuv.planes.plane_height[2],
             yuv.planes.plane_row_stride[0], yuv.planes.plane_row_stride[1],
             yuv.planes.plane_row_stride[2], extents_ok ? 1 : 0,
             bases_ok ? 1 : 0, strides_ok ? 1 : 0, struct_size_ok ? 1 : 0);
    verdict("Y9", "bayer-arw", host_arm(),
            extents_ok && total_ok && bases_ok && widths_ok && heights_ok &&
                strides_ok && struct_size_ok,
            detail);
}

/* ====================================================================== */
/* Y12 — FUSED-RGB PROVENANCE DISCRIMINATOR                               */
/*                                                                        */
/* PRE-REGISTERED IN FULL, BEFORE THIS CODE EXISTED:                      */
/*   native/tests/tmp/t126/t128-00-y12-prereg.txt                          */
/* Read that file before reading this one. It contains the decision table  */
/* (D1..D5), the anti-false-green obligations (G1..G3) and the explicit    */
/* statement of what Y12 does NOT claim. Nothing below may be reinterpreted */
/* against it after the fact.                                              */
/*                                                                        */
/* THE QUESTION THIS CASE ANSWERS, AND WHY NOTHING ELSE COULD              */
/* ---------------------------------------------------------------------- */
/* The fused yuv420 arm is wrong on Vulkan (Y7: max_abs 81/137/129 on      */
/* 12-14% of every plane) and byte-perfect on Metal. Two explanations      */
/* survive and the existing cases cannot tell them apart:                  */
/*   (i)  the fused demosaic+colour EXPRESSION TREE is miscompiled on this */
/*        driver, in which case the SHIPPING rgba8 fused kernel is wrong   */
/*        too and the problem is much wider than T12.6; or                 */
/*   (ii) the tree is fine evaluated once, and what breaks is the fused    */
/*        yuv420 KERNEL SHAPE -- that same deep tree re-evaluated at five  */
/*        coordinates per output pixel and inlined into three plane        */
/*        kernels.                                                          */
/*                                                                        */
/* Y4b cannot decide it either, and this is the subtle one: on bayer-arw   */
/* Y4b's "host-forward control" is built from decode_rgba8_default (:976), */
/* which on an unscaled Bayer decode IS the fused rgba8 kernel. So on that */
/* route the control's provenance is the very kernel family under          */
/* suspicion. A Y4b red there is real but it is UNATTRIBUTABLE.            */
/*                                                                        */
/* Y12 breaks the circle by decoding the same file FOUR ways in one        */
/* process, driving the pipeline's own route flag (raw_gpu_pipeline.cpp    */
/* :540-543), which since bda80348 gates fusion on SCALE alone and so      */
/* applies to BOTH output formats:                                         */
/*      A_rgba8 = rgba8 , fusion ON      B_rgba8 = rgba8 , fusion OFF      */
/*      A_yuv   = yuv420, fusion ON      B_yuv   = yuv420, fusion OFF      */
/* and reading M_rgb (A_rgba8 vs B_rgba8) against M_B (two-stage yuv420 vs */
/* its own host control). M_rgb asks the tree question with the yuv420     */
/* kernel shape removed; M_B asks the plane-write question with the fused  */
/* tree removed. Together they localise the defect to one of the two.      */
/*                                                                        */
/* WHY THE PASS CONDITION EXCLUDES M_A, deliberately: Y12 is a LOCALISER,  */
/* not a second copy of Y7. It must stay GREEN while the defect it         */
/* localises is still present, otherwise it merely duplicates Y7's red and */
/* stops being readable as an independent signal. M_A is REPORTED.         */
/*                                                                        */
/* THE BOUND ON M_rgb IS 1, NOT 0, and that is not a relaxation: the       */
/* fused-vs-two-stage rgba8 1-LSB cross-kernel residue is a pre-existing   */
/* recorded and closed finding (see Y7's header above, and the same        */
/* statement in the prereg). A tree miscompile of the kind (i) predicts    */
/* would land in the 81-137 range already measured, roughly two orders of  */
/* magnitude clear of this bound, so the two outcomes cannot be confused.  */
/* ====================================================================== */
void run_y12() {
    const char *path = "image_samples/raw_sample.arw";
    char detail[1600];

    /* RAII, same discipline as Y7/Y11: the flag is cleared on EVERY exit
     * path. A leaked flag would silently de-fuse every later case in this
     * process, which would look like a fix. */
    struct FusionOff {
        FusionOff() { test_env::set("DNG_RAW_FUSED_BAYER_RENDER", "0"); }
        ~FusionOff() { test_env::unset("DNG_RAW_FUSED_BAYER_RENDER"); }
    };

    /* The A legs (fusion on) are the shared default-route decodes. */
    SharedRgba &a_rgba_shared = shared_rgba8_default(path);
    const SharedYuv &a_yuv_shared = shared_yuv420(path);
    const Rgba &a_rgba = a_rgba_shared.rgba;
    const Yuv &a_yuv = a_yuv_shared.yuv;
    Rgba b_rgba;
    Yuv b_yuv;
    const int32_t e1 = a_rgba_shared.err, e3 = a_yuv_shared.err;
    int32_t e2 = 0, e4 = 0;
    const bool ok1 = a_rgba_shared.ok, ok3 = a_yuv_shared.ok;
    bool ok2, ok4;

    /* G1 — each leg's fused-dispatch delta is captured around that leg only,
     * so "fusion never engaged anywhere" cannot masquerade as agreement. */
    const uint64_t a_rgba_delta = a_rgba_shared.deltas.bayer;
    const uint64_t a_yuv_delta = a_yuv_shared.deltas.bayer;

    /* Host-only work overlaps the B decodes (HostWork): while both B legs
     * decode, the A legs' host control and hashes are built; while B_yuv
     * decodes, B_rgba8's hash, M_rgb (below) and B_rgba8's host control.
     * Every result is read only after its join(). */
    uint64_t hash_a_rgba = 0, hash_a_yuv = 0, hash_b_rgba = 0;
    HostWork a_work([&] {
        if (!ok1 || !ok3) return;
        shared_host_forward(a_rgba_shared);
        hash_a_rgba = content_hash64(a_rgba.bytes.data(), a_rgba.bytes.size());
        hash_a_yuv = content_hash64(a_yuv.bytes.data(), a_yuv.bytes.size());
    });

    /* ---- M_rgb: the fused rgba8 kernel against the two-stage rgba8 kernel,
     * per COLOUR CHANNEL. Alpha is skipped: it is a kernel-written constant
     * and including it would dilute the diff fraction by a quarter. Computed
     * whenever the two rgba8 legs have the same extent, and used only under
     * G2 (below), as before. */
    struct RgbDelta {
        int32_t max[3] = {0, 0, 0};
        size_t diff[3] = {0, 0, 0};
    };
    RgbDelta rgb_delta;
    bool rgb_delta_computed = false;
    std::vector<uint8_t> host_from_b;
    const auto b_rgba_host_work = [&] {
        hash_b_rgba = content_hash64(b_rgba.bytes.data(), b_rgba.bytes.size());
        if (!ok1 || a_rgba.w != b_rgba.w || a_rgba.h != b_rgba.h ||
            a_rgba.bytes.size() != b_rgba.bytes.size())
            return;
        const size_t rgb_pixels = static_cast<size_t>(a_rgba.w) * a_rgba.h;
        std::vector<RgbDelta> partials(kHostBandThreadLimit);
        run_bands(rgb_pixels, [&](size_t begin, size_t end, size_t band) {
            RgbDelta &p = partials[band];
            for (size_t i = begin; i < end; ++i) {
                for (int ch = 0; ch < 3; ++ch) {
                    const int32_t d =
                        static_cast<int32_t>(a_rgba.bytes[i * 4 + ch]) -
                        static_cast<int32_t>(b_rgba.bytes[i * 4 + ch]);
                    const int32_t ad = d < 0 ? -d : d;
                    if (ad > p.max[ch]) p.max[ch] = ad;
                    if (ad != 0) ++p.diff[ch];
                }
            }
        });
        for (const RgbDelta &p : partials) {
            for (int ch = 0; ch < 3; ++ch) {
                if (p.max[ch] > rgb_delta.max[ch]) rgb_delta.max[ch] = p.max[ch];
                rgb_delta.diff[ch] += p.diff[ch];
            }
        }
        rgb_delta_computed = true;
        oracle_forward_yuv420(b_rgba.bytes.data(), b_rgba.w, b_rgba.h,
                              &host_from_b);
    };
    std::unique_ptr<HostWork> b_work;

    const uint64_t b_before = raw_fused_bayer_render_count();
    uint64_t b_rgba_delta = 0, b_yuv_delta = 0;
    {
        FusionOff off;
        ok2 = decode_rgba8_default(path, &b_rgba, &e2);
        const uint64_t after_b_rgba = raw_fused_bayer_render_count();
        b_rgba_delta = after_b_rgba - b_before;
        if (ok2) b_work.reset(new HostWork(b_rgba_host_work));
        ok4 = decode_yuv420(path, &b_yuv, &e4);
        b_yuv_delta = raw_fused_bayer_render_count() - after_b_rgba;
    }
    a_work.join();
    if (b_work) b_work->join();

    if (!ok1 || !ok2 || !ok3 || !ok4) {
        snprintf(detail, sizeof(detail),
                 "%s: decode failed A_rgba8=%d(err=%d) B_rgba8=%d(err=%d) "
                 "A_yuv=%d(err=%d) B_yuv=%d(err=%d)",
                 path, ok1 ? 1 : 0, e1, ok2 ? 1 : 0, e2, ok3 ? 1 : 0, e3,
                 ok4 ? 1 : 0, e4);
        verdict("Y12", "bayer-arw", "fused-rgb-provenance", false, detail);
        return;
    }

    const bool g1 = (a_rgba_delta == 1u) && (a_yuv_delta == 1u) &&
                    (b_rgba_delta == 0u) && (b_yuv_delta == 0u);

    /* G2 — extents agree across all four legs, and the two yuv420 legs agree
     * with each other in size, so every comparison below spans real data. */
    const bool g2 = a_rgba.w == b_rgba.w && a_rgba.h == b_rgba.h &&
                    a_yuv.w == a_rgba.w && a_yuv.h == a_rgba.h &&
                    b_yuv.w == a_rgba.w && b_yuv.h == a_rgba.h &&
                    a_rgba.bytes.size() == b_rgba.bytes.size() &&
                    a_yuv.bytes.size() == b_yuv.bytes.size();

    /* M_rgb (computed by b_work above) counts only under G2. */
    int32_t rgb_max[3] = {0, 0, 0};
    size_t rgb_diff[3] = {0, 0, 0};
    size_t pixels = 0;
    if (g2 && rgb_delta_computed) {
        pixels = static_cast<size_t>(a_rgba.w) * a_rgba.h;
        for (int ch = 0; ch < 3; ++ch) {
            rgb_max[ch] = rgb_delta.max[ch];
            rgb_diff[ch] = rgb_delta.diff[ch];
        }
    }

    /* ---- the three plane comparisons. G3: spans come from the LITERAL
     * descriptor geometry of the arm being measured, never from an assumed
     * layout, so a descriptor defect cannot fold two planes into one
     * comparison. */
    struct PlaneCmp {
        size_t diff_bytes[3] = {0, 0, 0};
        int32_t max_abs[3] = {0, 0, 0};
        bool spans_ok = false;
    };
    auto compare_planes = [](const DecodeBytes &kernel,
                             const std::vector<uint8_t> &control,
                             const CeyxYuv420PlaneDescriptor &d) {
        PlaneCmp r;
        if (kernel.size() != control.size()) return r;
        size_t offset = 0;
        for (int p = 0; p < 3; ++p) {
            const size_t n = static_cast<size_t>(d.plane_width[p]) *
                             static_cast<size_t>(d.plane_height[p]);
            if (offset + n > kernel.size()) return r;
            const ByteDiff diff =
                compare_bytes(kernel.data() + offset, control.data() + offset, n);
            r.max_abs[p] = diff.max_abs;
            r.diff_bytes[p] = diff.diff_count;
            if (p < 2) offset = plane_spans(d.plane_width[0], d.plane_height[0]).offset[p + 1];
        }
        r.spans_ok = true;
        return r;
    };

    PlaneCmp m_a, m_b, m_x;
    if (g2) {
        /* host_from_a and host_from_b were built by a_work and b_work. */
        const std::vector<uint8_t> &host_from_a =
            shared_host_forward(a_rgba_shared);
        m_a = compare_planes(a_yuv.bytes, host_from_a, a_yuv.planes);
        m_b = compare_planes(b_yuv.bytes, host_from_b, b_yuv.planes);
        m_x = compare_planes(a_yuv.bytes, host_from_b, a_yuv.planes);
    }

    const bool rgb_within_1 =
        g2 && rgb_max[0] <= 1 && rgb_max[1] <= 1 && rgb_max[2] <= 1;
    const bool b_exact = m_b.spans_ok && m_b.diff_bytes[0] == 0 &&
                         m_b.diff_bytes[1] == 0 && m_b.diff_bytes[2] == 0;

    /* The pre-registered verdict, verbatim from the prereg's VERDICT POLICY:
     * G1 && G2 && G3 && (M_rgb max <= 1) && (M_B diff_bytes == 0). M_A is
     * reported and is NOT a pass condition — see this case's header. */
    const bool ok = g1 && g2 && m_a.spans_ok && m_b.spans_ok && m_x.spans_ok &&
                    rgb_within_1 && b_exact;

    snprintf(
        detail, sizeof(detail),
        "%s %dx%d | G1 counter_delta=[A_rgba8:%llu A_yuv:%llu B_rgba8:%llu "
        "B_yuv:%llu expect 1,1,0,0]=%d G2 extents=%d | M_rgb "
        "fused_vs_twostage_rgba8 max_abs=[R:%d G:%d B:%d] bound=1 "
        "diff_fraction=[R:%f G:%f B:%f] | M_B twostage_yuv_vs_hostctl "
        "diff_bytes=[%zu,%zu,%zu] max_abs=[%d,%d,%d] | M_A "
        "fused_yuv_vs_hostctl(fused_rgba8) diff_bytes=[%zu,%zu,%zu] "
        "max_abs=[%d,%d,%d] REPORTED-NOT-ASSERTED | M_X "
        "fused_yuv_vs_hostctl(twostage_rgba8) diff_bytes=[%zu,%zu,%zu] "
        "max_abs=[%d,%d,%d] | hash64 A_rgba8=%016" PRIx64 " B_rgba8=%016" PRIx64
        " A_yuv=%016" PRIx64 " B_yuv=%016" PRIx64
        " | prereg=native/tests/tmp/t126/t128-00-y12-prereg.txt",
        path, a_rgba.w, a_rgba.h, (unsigned long long)a_rgba_delta,
        (unsigned long long)a_yuv_delta, (unsigned long long)b_rgba_delta,
        (unsigned long long)b_yuv_delta, g1 ? 1 : 0, g2 ? 1 : 0, rgb_max[0],
        rgb_max[1], rgb_max[2],
        pixels ? (double)rgb_diff[0] / (double)pixels : 0.0,
        pixels ? (double)rgb_diff[1] / (double)pixels : 0.0,
        pixels ? (double)rgb_diff[2] / (double)pixels : 0.0,
        m_b.diff_bytes[0], m_b.diff_bytes[1], m_b.diff_bytes[2],
        m_b.max_abs[0], m_b.max_abs[1], m_b.max_abs[2], m_a.diff_bytes[0],
        m_a.diff_bytes[1], m_a.diff_bytes[2], m_a.max_abs[0], m_a.max_abs[1],
        m_a.max_abs[2], m_x.diff_bytes[0], m_x.diff_bytes[1],
        m_x.diff_bytes[2], m_x.max_abs[0], m_x.max_abs[1], m_x.max_abs[2],
        hash_a_rgba, hash_b_rgba, hash_a_yuv,
        content_hash64(b_yuv.bytes.data(), b_yuv.bytes.size()));
    verdict("Y12", "bayer-arw", "fused-rgb-provenance", ok, detail);
}

}  // namespace

int main(int argc, char **argv) {
    // Halide #8497: release the GPU while the driver is alive, not in the DLL-unload destructor.
    std::atexit(ceyx_native_release_gpu);
    /* Optional case filter: argv[1] = lowercase case id (e.g. "y13") runs only
     * that case; no argument runs the full suite. Lets device runs split per
     * case to fit a foreground time budget. */
    const char *only = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    auto want = [&](const char *id) {
        const bool run = only == nullptr || strcmp(only, id) == 0;
        if (run) ++ran;
        return run;
    };
    printf("=== T12 milestone 4 — yuv420 output correctness (Y1..Y9) ===\n");
    printf("ARM/BACKEND for every case below: %s\n", host_arm());
    printf("Pre-registered bounds and mutation list: "
           "native/tests/tmp/t12c-00-prereg.txt\n");
    printf("Run from the REPO ROOT — sample paths are relative.\n\n");

    /* Route labels match the three Stage-4-class call sites in
     * raw_gpu_pipeline.cpp (:712 Bayer, :978 X-Trans, :1234 linear-RGB). */
    const std::vector<std::pair<std::string, std::string>> corpus = {
        {"image_samples/raw_sample.arw", "bayer-arw"},
        {"image_samples/raw_corpus/fuji_xt3.raf", "xtrans-raf"},
        {"image_samples/raw_corpus/sigma_sd_quattro_h_23.x3f",
         "linearrgb-x3f"},
    };

    if (want("y1")) run_y1("image_samples/raw_sample.arw", "bayer-arw");
    if (want("y2")) run_y2();
    if (want("y4a")) run_y4a();
    if (want("y4b")) run_y4b(corpus);
    if (want("y5")) run_y5("image_samples/raw_sample.arw", "bayer-arw");
    if (want("y6")) run_y6();
    if (want("y11")) run_y11();
    if (want("y7")) run_y7();
    if (want("y13")) run_y13();
    if (want("y14")) run_y14();
    if (want("y8")) run_y8();
    if (want("y9")) run_y9();
    /* Y12 runs LAST among the assertions: it drives the fusion route flag,
     * and placing it after every other case means even a leaked flag (which
     * its own RAII forbids) could not re-route an earlier case. */
    if (want("y12")) run_y12();

    if (ran == 0) {
        printf("[filter] unknown case id '%s' -> no case ran -> FAIL\n", only);
        ++g_fail;
    }

    printf("\n=== SUMMARY pass=%d fail=%d n/a=%d arm=%s ===\n", g_pass, g_fail,
           g_na, host_arm());
    printf("VERDICT=%s\n", g_fail == 0 ? "PASS" : "FAIL");
    return g_fail == 0 ? 0 : 1;
}
