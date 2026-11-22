// Generic RAW route, end to end: router -> LibRaw frontend -> adapter ->
// fused normalize+demosaic -> shared Stage4 -> RGBA pool -> FFI.
//
// X-Trans ships as a product route, so the former
// "xtrans-unsupported" expectation is now a success expectation, and every
// remaining layout class is asserted to route to an explicit
// kRawErrLayoutUnsupported instead of reaching any kernel.
//
// No RAF sample exists in this checkout (both manifest entries are absent), so
// the file-driven X-Trans cases SKIP. The synthetic X-Trans case below is the
// runtime coverage of the X-Trans branch: it drives raw_pipeline_decode_to_rgba
// with an in-memory canonical-tile mosaic and needs no corpus file.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ceyx_decode_into.h"
#include "dng_ffi_api.h"
#include "dng_pipeline.h"
#include "libraw_gpu_input_adapter.h"
#include "raw_contract_validate.h"
#include "raw_ffi_api.h"
#include "raw_gpu_pipeline.h"
#include "raw_test_support.h"
#include "test_report.h"
#include "test_environment.h"

// Defined in src/pipeline/libraw_gpu_input_adapter.cpp, reached here through
// libdng_decoder_native. Not in libraw_gpu_input_adapter.h because that header is
// outside the Stage 1 file-ownership boundary. Returns the PCS white the
// camera_to_pcs contract is stated against.
extern "C" void raw_pcs_white(float out3[3]);

namespace {

int checked = 0;

void report(const char* name, const char* id, bool ok, const char* detail) {
    const std::string full_name = id ? std::string(id) + " " + name : std::string(name);
    test_report::report("RawE2E", full_name.c_str(), ok, detail);
}

using Sample = raw_test_support::RawManifestSample;
using raw_test_support::fileExists;

std::vector<Sample> loadManifest(const char* path) {
    return raw_test_support::loadRawManifest(path);
}

bool alphaAll255(const uint8_t* rgba, size_t pixels) {
    for (size_t i = 0; i < pixels; ++i) {
        if (rgba[i * 4 + 3] != 255) return false;
    }
    return true;
}

// Mean of (R+G+B)/3 over the central 20% crop ([0.4W,0.6W) x [0.4H,0.6H)),
// normalised to [0,1] by /255. Same formula as the scratch oracle harness
// so the two numbers are comparable.
double centralCropMeanLumaRgba(const uint8_t* rgba, uint32_t w, uint32_t h) {
    uint32_t x0 = static_cast<uint32_t>(w * 0.4);
    uint32_t x1 = static_cast<uint32_t>(w * 0.6);
    uint32_t y0 = static_cast<uint32_t>(h * 0.4);
    uint32_t y1 = static_cast<uint32_t>(h * 0.6);
    double sum = 0.0;
    uint64_t n = 0;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const uint8_t* px = rgba + (static_cast<size_t>(y) * w + x) * 4;
            sum += (static_cast<double>(px[0]) + px[1] + px[2]) / 3.0 / 255.0;
            ++n;
        }
    }
    return n ? sum / static_cast<double>(n) : -1.0;
}

// ---------------------------------------------------------------------------
// Minimal SHA-256 (FIPS 180-4). Self-contained so the corpus hash gate needs no
// extra dependency and behaves identically on every platform.
// ---------------------------------------------------------------------------
struct Sha256 {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    uint8_t block[64] = {};
    size_t block_len = 0;
    uint64_t total_bits = 0;

    static uint32_t ror(uint32_t v, uint32_t n) { return (v >> n) | (v << (32 - n)); }

    void compress(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
            0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
            0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
            0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
            0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
            0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
            0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
            0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
            0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
            0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(p[i * 4]) << 24) |
                   (static_cast<uint32_t>(p[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(p[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(p[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            const uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void update(const uint8_t* data, size_t len) {
        total_bits += static_cast<uint64_t>(len) * 8;
        while (len > 0) {
            const size_t take = (64 - block_len) < len ? (64 - block_len) : len;
            std::memcpy(block + block_len, data, take);
            block_len += take;
            data += take;
            len -= take;
            if (block_len == 64) {
                compress(block);
                block_len = 0;
            }
        }
    }

    std::string hex() {
        uint8_t pad[72] = {0x80};
        const size_t pad_len = (block_len < 56) ? (56 - block_len) : (120 - block_len);
        update(pad, pad_len);
        total_bits -= static_cast<uint64_t>(pad_len) * 8;  // padding is not message
        uint8_t len_be[8];
        for (int i = 0; i < 8; ++i) {
            len_be[i] = static_cast<uint8_t>((total_bits >> (56 - i * 8)) & 0xff);
        }
        const uint64_t saved = total_bits;
        update(len_be, 8);
        total_bits = saved;
        char out[65];
        for (int i = 0; i < 8; ++i) {
            std::snprintf(out + i * 8, 9, "%08x", h[i]);
        }
        return std::string(out, 64);
    }
};

std::string sha256Hex(const uint8_t* data, size_t len) {
    Sha256 s;
    s.update(data, len);
    return s.hex();
}

std::map<std::string, std::string> loadHashes(const char* path) {
    std::map<std::string, std::string> out;
    std::ifstream in(path);
    if (!in.good()) return out;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t pos = 0;
    while ((pos = text.find('"', pos)) != std::string::npos) {
        const size_t key_end = text.find('"', pos + 1);
        if (key_end == std::string::npos) break;
        const std::string key = text.substr(pos + 1, key_end - pos - 1);
        const size_t colon = text.find(':', key_end);
        if (colon == std::string::npos) break;
        const size_t val_start = text.find('"', colon);
        if (val_start == std::string::npos) break;
        const size_t val_end = text.find('"', val_start + 1);
        if (val_end == std::string::npos) break;
        out[key] = text.substr(val_start + 1, val_end - val_start - 1);
        pos = val_end + 1;
    }
    return out;
}

bool writeHashes(const char* path, const std::map<std::string, std::string>& hashes) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.good()) return false;
    out << "{\n";
    size_t i = 0;
    for (const auto& kv : hashes) {
        out << "  \"" << kv.first << "\": \"" << kv.second << "\"";
        out << (++i == hashes.size() ? "\n" : ",\n");
    }
    out << "}\n";
    return out.good();
}

// Byte-level no-drift gate shared by every file-driven success branch
// (Bayer, X-Trans, linear-RGB/Foveon). Records the digest into `recorded`
// (so a --record-hashes run seeds every layout, not just Bayer) and, when not
// recording, compares against the baseline with the SAME missing-baseline
// convention the Bayer branch established: a missing entry prints a
// hash-baseline line and does NOT fail, a present entry is reported and
// counted. Returns true iff a comparison was performed and matched (used by
// per-layout aggregate verdicts); a skipped/absent baseline returns false.
// `digest` is the SHA-256 of the sample's RGBA output (see PendingHash).
bool recordAndCompareHash(const std::string& id, const std::string& digest,
                          bool record_hashes,
                          const std::map<std::string, std::string>& baseline,
                          std::map<std::string, std::string>& recorded,
                          int& compared, bool& all_match) {
    recorded[id] = digest;
    const auto it = baseline.find(id);
    if (record_hashes) {
        std::printf("[RawE2E] hash-record %s sha256=%s\n", id.c_str(),
                    digest.c_str());
        return false;
    }
    if (it == baseline.end()) {
        // A sample that decoded successfully but has NO recorded baseline
        // means the no-drift gate is silently disarmed for this layout: the
        // very regression it exists to catch would pass green. Fail loudly so
        // a newly added corpus file cannot ship an unseeded (vacuous) gate.
        // Seeding is the explicit, separate `--record-hashes` run.
        char detail[200];
        std::snprintf(detail, sizeof(detail),
                      "no recorded baseline (run --record-hashes to seed) "
                      "sha256=%s",
                      digest.c_str());
        report("hash-baseline-missing", id.c_str(), false, detail);
        ++compared;
        all_match = false;
        return false;
    }
    char detail[200];
    std::snprintf(detail, sizeof(detail), "sha256=%s want=%s", digest.c_str(),
                  it->second.c_str());
    const bool ok = digest == it->second;
    report("hash", id.c_str(), ok, detail);
    ++compared;
    if (!ok) all_match = false;
    return ok;
}

// the suite owns its own RGBA output, because the native RGBA pool is
// being retired. The vector IS the release: no explicit free, and no way to
// forget one. Sized from the pipeline's own probe rather than a constant, so a
// kRawErrDstTooSmall regression still shows up as a refusal instead of being
// masked by slack.
struct TestRgbaBuffer {
    std::vector<uint8_t> data;
    explicit TestRgbaBuffer(size_t bytes) : data(bytes, 0) {}
    uint8_t* ptr() { return data.data(); }
    size_t size() const { return data.size(); }
};

// `max_long_edge` mirrors RawDevelopParams::max_output_long_edge, so a sized
// decode is sized from the SAME rule the decode itself applies. When the probe
// fails there is no extent to size from — that is the normal case for the
// expected-failure corpus entries, which never reach an output write — so the
// buffer stays minimal but NON-NULL, keeping the call on the caller-buffer
// route without inventing a size.
TestRgbaBuffer probeSizedBuffer(const char* path, uint32_t max_long_edge = 0) {
    uint32_t w = 0, h = 0;
    if (path && raw_pipeline_probe_output_size(path, max_long_edge, &w, &h) ==
                    kRawSuccess &&
        w != 0 && h != 0) {
        return TestRgbaBuffer(static_cast<size_t>(w) * h * 4);
    }
    return TestRgbaBuffer(4);
}

// Foveon fusion (2026-10-02). One linear-RGB FILE decode through the same
// public entry and develop parameters as the manifest loop, returning the
// output SHA-256 and how far the fused linear-RGB counter moved during it.
struct LinearRgbDecodeArm {
    RawErrorCode rc = kRawErrKernelFailed;
    std::string sha;
    uint64_t fused_delta = 0;
};

LinearRgbDecodeArm decodeLinearRgbArm(const std::string& path,
                                      uint32_t max_long_edge) {
    LinearRgbDecodeArm arm;
    RawDevelopParams develop{};
    develop.tone_curve_strength = 1.0f;
    develop.output_space = kRawOutputColorSpaceSrgb;
    develop.max_output_long_edge = max_long_edge;
    RawPipelineResult result;
    TestRgbaBuffer buf = probeSizedBuffer(path.c_str(), max_long_edge);
    const uint64_t before = raw_fused_linear_rgb_render_count();
    arm.rc = raw_pipeline_decode_file_into(path.c_str(), develop, buf.ptr(),
                                           buf.size(), result);
    arm.fused_delta = raw_fused_linear_rgb_render_count() - before;
    if (arm.rc == kRawSuccess && result.rgba_ptr && result.rgba_size > 0) {
        arm.sha = sha256Hex(result.rgba_ptr, result.rgba_size);
    }
    return arm;
}

// One manifest-loop decode (default route, the develop parameters every
// default-route check below uses), kept so the later checks that need exactly
// this decode read it instead of decoding the same file again. The buffer is
// kept only for the X-Trans samples, whose fused A/B compares the bytes.
struct ManifestDecode {
    RawErrorCode rc = kRawErrKernelFailed;
    RawPipelineResult result;
    TestRgbaBuffer buffer{0};
    double central_luma = -1.0;   // valid only when rc == kRawSuccess with pixels
    uint64_t fused_xtrans_delta = 0;
};

// The no-drift SHA-256 of one manifest-loop output, computed on its own thread
// while the loop decodes the next file (the digest is CPU work, the decode is
// mostly GPU work). The output buffer stays owned by its ManifestDecode until
// the digest is joined; the counters it feeds are the sample's layout's.
struct PendingHash {
    std::string id;
    std::future<std::string> digest;
    int* compared;
    bool* all_match;
};

// RAII: the two-stage control flag is cleared on EVERY exit path. A leaked
// flag would silently de-fuse every later linear-RGB case in this process.
struct LinearRgbFusionOff {
    LinearRgbFusionOff() { test_env::set("DNG_RAW_FUSED_LINEAR_RGB_RENDER", "0"); }
    ~LinearRgbFusionOff() { test_env::unset("DNG_RAW_FUSED_LINEAR_RGB_RENDER"); }
};

// ---------------------------------------------------------------------------
// Synthetic X-Trans frame, shared by the routing case, the FujiGreen
// kernel-contract case and the pixel-exact case
// Every caller drives the SAME 72x48 mosaic through the SAME
// public entry, so the only variable between runs is the 6x6 colour tile.
// ---------------------------------------------------------------------------
constexpr int kSynthW = 72;      // both multiples of the 6x6 tile
constexpr int kSynthH = 48;

// Canonical Fujifilm arrangement, i.e. what raw_classify_layout accepts as
// kRawLayoutClassXTrans6x6. Same tile as src/pipeline/raw_contract_validate.cpp's
// kCanonicalXTrans (R=0, G=1, B=2).
const RawColorKey kCanonicalTile[36] = {
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyRed,
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyBlue,
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyBlue,
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyRed,
    kRawColorKeyBlue,  kRawColorKeyRed,   kRawColorKeyGreen,
    kRawColorKeyRed,   kRawColorKeyBlue,  kRawColorKeyGreen,
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyBlue,
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyRed,
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyRed,
    kRawColorKeyGreen, kRawColorKeyGreen, kRawColorKeyBlue,
    kRawColorKeyRed,   kRawColorKeyBlue,  kRawColorKeyGreen,
    kRawColorKeyBlue,  kRawColorKeyRed,   kRawColorKeyGreen,
};

// Deterministic non-uniform mosaic: the same expression the X-Trans case used,
// so its recorded behaviour is unchanged.
void fillSyntheticMosaic(uint16_t* storage) {
    for (int y = 0; y < kSynthH; ++y) {
        for (int x = 0; x < kSynthW; ++x) {
            storage[y * kSynthW + x] =
                static_cast<uint16_t>(600 + ((x * 37 + y * 91) % 9000));
        }
    }
}

// Fills a contract-compliant camera_to_pcs for the synthetic fixtures.
//
// This used to be a bare IDENTITY. Since the Stage 1 colour change,
// camera_to_pcs is contractually WHITE-PRESERVING: it must map a neutral
// (white-balanced) camera triple onto the PCS white,
// camera_to_pcs * (1,1,1) == XYZ(D50) == (0.9643, 1.0000, 0.8251). The identity
// maps it to (1,1,1) instead, so the old fixture was an input the adapter can no
// longer emit for any real file.
//
// It looked fine only by accident: the deleted row-to-neutral normalisation
// forced every row of ProPhoto_fromPCS * I to sum to 1, which made a grey patch
// render grey. Once that normalisation was removed -- correctly, it was the bug
// -- the out-of-contract matrix passed through untouched and the synthetic
// frame's greys picked up a +21% linear blue cast (+11% in 8-bit code after the
// sRGB transfer, observed as 129 -> 143 on the exactly-neutral golden pixels).
//
// Row-scaling the identity onto the PCS white is therefore diag(pcs_white). The
// scaling is written out as a loop rather than collapsed to that constant so the
// operation stays obviously the same one the adapter's fallback route performs,
// and so it stays correct if the base matrix is ever changed to something other
// than the identity. Same fix as makeInput() in test_raw_render_params.cpp.
void setContractCompliantCameraToPcs(float m9[9]) {
    const float base[9] = {1.0f, 0.0f, 0.0f,
                           0.0f, 1.0f, 0.0f,
                           0.0f, 0.0f, 1.0f};
    float white[3];
    raw_pcs_white(white);
    for (int r = 0; r < 3; ++r) {
        const double sum = static_cast<double>(base[r * 3 + 0]) +
                           static_cast<double>(base[r * 3 + 1]) +
                           static_cast<double>(base[r * 3 + 2]);
        const double s = static_cast<double>(white[r]) / sum;
        for (int c = 0; c < 3; ++c) {
            m9[r * 3 + c] = static_cast<float>(base[r * 3 + c] * s);
        }
    }
}

// Runs the synthetic frame with the given 36-entry tile. On success `rgba`
// holds a COPY of the pool buffer (the pool buffer itself is released before
// returning, so no checkout survives this helper on any path).
RawErrorCode runSyntheticXTrans(const RawColorKey* tile,
                                std::vector<uint8_t>& rgba,
                                uint32_t& out_w, uint32_t& out_h,
                                RawDecodeDiagnostics& diag,
                                int32_t output_format = 0) {
    static uint16_t storage[kSynthW * kSynthH];
    fillSyntheticMosaic(storage);

    RawPlaneView plane{};
    plane.data = storage;
    plane.byte_size = sizeof(storage);
    plane.width = kSynthW; plane.height = kSynthH;
    plane.row_stride_bytes = kSynthW * 2; plane.pixel_stride_bytes = 2;

    RawGpuInput in{};
    in.planes = &plane; in.plane_count = 1;
    in.layout.sample_model = kRawSampleModelCfa;
    in.layout.sample_type = kRawSampleTypeU16;
    in.layout.plane_count = 1;
    in.layout.components_per_pixel = 1;
    in.layout.cfa_repeat_width = 6;
    in.layout.cfa_repeat_height = 6;
    in.layout.cfa_pattern = tile;
    in.layout.cfa_pattern_count = 36;
    in.active_area = RawRect{0, 0, kSynthW, kSynthH};
    in.default_crop = RawRect{0, 0, kSynthW, kSynthH};
    in.black.repeat_width = 1; in.black.repeat_height = 1;
    in.black.values[0] = 512.0f;
    for (int i = 0; i < 4; ++i) {
        in.white_level[i] = 16383.0f;
        in.as_shot_neutral[i] = 1.0f;
    }
    in.camera_to_pcs.valid = 1;
    in.camera_to_pcs.out_rows = 3; in.camera_to_pcs.in_cols = 3;
    setContractCompliantCameraToPcs(in.camera_to_pcs.m);

    RawDevelopParams develop{};
    develop.tone_curve_strength = 1.0f;
    develop.output_space = kRawOutputColorSpaceSrgb;
    develop.output_format = output_format;

    RawPipelineResult out;
    // the caller owns the output. `rgba` IS the decode destination, so the
    // former copy-then-release pair collapses into a resize, and there is no
    // pool checkout to forget. Sized by the contract's own sizing function
    // (raw_ffi_api.h), so rgba8 stays w*h*4 byte-for-byte and yuv420 gets
    // its layout's byte count.
    const int64_t destination_bytes =
        ceyx_output_format_byte_count(output_format, kSynthW, kSynthH);
    rgba.assign(destination_bytes > 0 ? static_cast<size_t>(destination_bytes) : 0, 0);
    const RawErrorCode rc =
        raw_pipeline_decode_to_rgba_into(in, develop, rgba.data(), rgba.size(), out);
    out_w = out.width;
    out_h = out.height;
    diag = out.diag;
    // coverage: the release call proved every checkout was returned; the
    // caller-ownership equivalent is that a success publishes the CALLER's
    // address and a failure publishes none.
    if (out.rgba_ptr == rgba.data()) {
        rgba.resize(out.rgba_size);
    } else {
        rgba.clear();
    }
    return rc;
}

// X-Trans fusion (2026-10-02): A/B byte comparison for xtrans-fused-ab.
// kXTransFusedAbMaxAbs is 0 (byte identity, the expected outcome because the
// fused kernel reproduces the two-stage u16 rounding). It may be set to 1 ONLY
// by the contract's pre-registered R-2 procedure (plan XT-6), never to make a
// red run green.
constexpr int kXTransFusedAbMaxAbs = 0;

struct AbByteComparison {
    bool same_size = false;
    size_t diff_bytes = 0;
    int max_abs = 0;
};

AbByteComparison compareAbBytes(const uint8_t* fused, size_t fused_size,
                                const uint8_t* two_stage, size_t two_stage_size) {
    AbByteComparison result;
    result.same_size = (fused_size == two_stage_size) && fused_size > 0;
    if (!result.same_size) return result;
    for (size_t i = 0; i < fused_size; ++i) {
        const int delta = static_cast<int>(fused[i]) - static_cast<int>(two_stage[i]);
        const int magnitude = delta < 0 ? -delta : delta;
        if (magnitude != 0) ++result.diff_bytes;
        if (magnitude > result.max_abs) result.max_abs = magnitude;
    }
    return result;
}

// RAII: DNG_RAW_FUSED_XTRANS_RENDER=0 for the lifetime of the object, cleared
// on EVERY exit path (a leaked flag would silently de-fuse every later case).
struct XTransFusionOff {
    XTransFusionOff() { test_env::set("DNG_RAW_FUSED_XTRANS_RENDER", "0"); }
    ~XTransFusionOff() { test_env::unset("DNG_RAW_FUSED_XTRANS_RENDER"); }
};

// P19: synthetic linear-RGB frame. This is the runtime coverage of the Foveon
// branch: it drives raw_pipeline_decode_to_rgba with an in-memory 3-component
// interleaved buffer and needs no corpus file, so the branch has deterministic
// per-component correctness coverage independent of whether a real .x3f
// sample is present.
//
// On success `rgba` holds a COPY of the pool buffer; the pool buffer itself is
// released before returning, so no checkout survives this helper on any path.
RawErrorCode runSyntheticLinearRgb(std::vector<uint8_t>& rgba,
                                   uint32_t& out_w, uint32_t& out_h,
                                   RawDecodeDiagnostics& diag) {
    static uint16_t storage[kSynthW * kSynthH * 3];
    for (int y = 0; y < kSynthH; ++y) {
        for (int x = 0; x < kSynthW; ++x) {
            for (int c = 0; c < 3; ++c) {
                // Deterministic and per-component distinct, so a branch that
                // reads the wrong component produces a visibly wrong pixel
                // rather than a plausible one.
                storage[(y * kSynthW + x) * 3 + c] =
                    static_cast<uint16_t>(600 + ((x * 37 + y * 91 + c * 1301) % 9000));
            }
        }
    }

    RawPlaneView plane{};
    plane.data = storage;
    plane.byte_size = sizeof(storage);
    plane.width = kSynthW; plane.height = kSynthH;
    plane.row_stride_bytes = static_cast<int64_t>(kSynthW) * 3 * 2;
    plane.pixel_stride_bytes = 6;

    RawGpuInput in{};
    in.planes = &plane; in.plane_count = 1;
    in.layout.sample_model = kRawSampleModelLinearRgb;
    in.layout.sample_type = kRawSampleTypeU16;
    in.layout.memory_layout = kRawMemoryLayoutInterleaved;
    in.layout.geometry = kRawGeometryRectilinear;
    in.layout.plane_count = 1;
    in.layout.components_per_pixel = 3;
    in.layout.cfa_repeat_width = 0;
    in.layout.cfa_repeat_height = 0;
    in.layout.cfa_pattern = nullptr;
    in.layout.cfa_pattern_count = 0;
    in.active_area = RawRect{0, 0, kSynthW, kSynthH};
    in.default_crop = RawRect{0, 0, kSynthW, kSynthH};
    // Spatial tile is a 1x1 ZERO for this layout; the black level lives in
    // component_black exactly once (see the adapter).
    in.black.repeat_width = 1; in.black.repeat_height = 1;
    in.black.values[0] = 0.0f;
    in.component_black[0] = 512.0f;
    in.component_black[1] = 520.0f;
    in.component_black[2] = 500.0f;
    in.component_black[3] = 0.0f;
    for (int i = 0; i < 4; ++i) {
        in.white_level[i] = 16383.0f;
        in.as_shot_neutral[i] = 1.0f;
    }
    in.camera_to_pcs.valid = 1;
    in.camera_to_pcs.out_rows = 3; in.camera_to_pcs.in_cols = 3;
    setContractCompliantCameraToPcs(in.camera_to_pcs.m);

    RawDevelopParams develop{};
    develop.tone_curve_strength = 1.0f;
    develop.output_space = kRawOutputColorSpaceSrgb;

    RawPipelineResult out;
    // see runSyntheticXTrans — the caller owns the output buffer.
    rgba.assign(static_cast<size_t>(kSynthW) * kSynthH * 4, 0);
    const RawErrorCode rc =
        raw_pipeline_decode_to_rgba_into(in, develop, rgba.data(), rgba.size(), out);
    out_w = out.width;
    out_h = out.height;
    diag = out.diag;
    if (out.rgba_ptr == rgba.data()) {
        rgba.resize(out.rgba_size);
    } else {
        rgba.clear();
    }
    return rc;
}

}  // namespace

int test_raw_end_to_end_main(int argc, char** argv) {
    const char* manifest = "native/tests/raw_corpus_manifest.json";
    const char* hashes_path = "native/tests/raw_bayer_output_hashes.json";
    bool record_hashes = false;
    // Prints the observed RGBA at the N2 coordinates in source form. Recording
    // is a separate, explicit run: the assertion never self-heals.
    bool record_pixels = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--record-hashes") == 0) {
            record_hashes = true;
        } else if (std::strcmp(argv[i], "--record-pixels") == 0) {
            record_pixels = true;
        } else if (i + 1 < argc && std::strcmp(argv[i], "--manifest") == 0) {
            manifest = argv[++i];
        } else if (i + 1 < argc && std::strcmp(argv[i], "--hashes") == 0) {
            hashes_path = argv[++i];
        }
    }
    // The corpus hash gate is only trustworthy if the digest itself is right; a
    // broken SHA-256 would still produce a self-consistent baseline and compare
    // green forever. Two FIPS 180-4 vectors, one of which crosses the 55-byte
    // padding boundary that a hand-rolled finalizer is most likely to get wrong.
    {
        const char kAbc[] = "abc";
        const char kLong[] =
            "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        const std::string got_abc =
            sha256Hex(reinterpret_cast<const uint8_t*>(kAbc), 3);
        const std::string got_empty = sha256Hex(nullptr, 0);
        const std::string got_long =
            sha256Hex(reinterpret_cast<const uint8_t*>(kLong), sizeof(kLong) - 1);
        const bool ok =
            got_abc == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" &&
            got_empty == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" &&
            got_long == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1";
        char detail[240];
        std::snprintf(detail, sizeof(detail), "abc=%s empty_ok=%d long_ok=%d",
                      got_abc.c_str(),
                      got_empty == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" ? 1 : 0,
                      got_long == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" ? 1 : 0);
        report("sha256-selfcheck", nullptr, ok, detail);
    }

    const std::vector<Sample> samples = loadManifest(manifest);
    const std::map<std::string, std::string> baseline = loadHashes(hashes_path);
    std::map<std::string, std::string> recorded;
    std::string first_bayer;
    std::string first_xtrans;
    // Aggregate for the bayer-unchanged gate below: a vacuous PASS would be
    // worse than no line at all, so the count of actually-compared samples is
    // tracked next to the verdict.
    int bayer_hash_compared = 0;
    bool bayer_hash_all_match = true;
    int xtrans_hash_compared = 0;
    bool xtrans_hash_all_match = true;
    int linear_hash_compared = 0;
    bool linear_hash_all_match = true;
    std::string first_linear_path, first_linear_id;
    // Manifest-loop decodes by file path, read by the fused A/B, mid-grey pin
    // and underexposure checks below.
    std::map<std::string, ManifestDecode> manifest_decodes;
    LinearRgbDecodeArm first_linear_default_arm;
    std::vector<PendingHash> pending_hashes;
    const auto queueHash = [&pending_hashes](const std::string& id,
                                             const RawPipelineResult& decoded,
                                             int& compared, bool& all_match) {
        const uint8_t* rgba = decoded.rgba_ptr;
        const size_t rgba_size = decoded.rgba_size;
        pending_hashes.push_back(PendingHash{
            id, std::async(std::launch::async, [rgba, rgba_size] { return sha256Hex(rgba, rgba_size); }),
            &compared, &all_match});
    };

    for (const Sample& s : samples) {
        if (s.id.rfind("malformed_", 0) == 0) continue;   // test_raw_hardening (malformed_x3f etc.) owns these
        // expect_route "frontend_only" entries are explicitly NOT router corpus
        // samples (see the manifest note on frontend_switch_lossless_dng): they
        // exist to exercise the frontend's forced-backend switch, and the router
        // still sends them to the DNG SDK route. Driving them through the
        // generic-route expectations below would assert a contradiction.
        if (s.expect_route == "frontend_only") {
            test_report::reportSkip("RawE2E", s.id.c_str(), "frontend-only-sample");
            continue;
        }
        if (!fileExists(s.path)) {
            test_report::reportSkip("RawE2E", s.id.c_str(), "missing-file");
            continue;
        }

        RawDevelopParams develop{};
        develop.tone_curve_strength = 1.0f;
        develop.output_space = kRawOutputColorSpaceSrgb;

        RawPipelineResult result;
        TestRgbaBuffer buf = probeSizedBuffer(s.path.c_str());
        const uint64_t linear_fused_before = raw_fused_linear_rgb_render_count();
        const uint64_t xtrans_fused_before = raw_fused_xtrans_render_count();
        const RawErrorCode rc = raw_pipeline_decode_file_into(
            s.path.c_str(), develop, buf.ptr(), buf.size(), result);
        const uint64_t linear_fused_delta =
            raw_fused_linear_rgb_render_count() - linear_fused_before;
        const uint64_t xtrans_fused_delta =
            raw_fused_xtrans_render_count() - xtrans_fused_before;
        ++checked;
        char detail[320];

        if (s.expect_layout == "bayer2x2" && s.expect_error == "kRawSuccess") {
            const bool alpha_ok = rc == kRawSuccess && result.rgba_ptr &&
                alphaAll255(result.rgba_ptr,
                            static_cast<size_t>(result.width) * result.height);
            std::snprintf(detail, sizeof(detail),
                          "size=%ux%u alpha=%s backend=%s repack=%lld rc=%s",
                          result.width, result.height, alpha_ok ? "255" : "BAD",
                          raw_backend_name(result.diag.unpack_backend),
                          static_cast<long long>(result.diag.raw_repack_bytes),
                          raw_error_name(rc));
            report("", s.id.c_str(),
                   alpha_ok && result.width > 0 && result.height > 0 &&
                       result.diag.raw_repack_bytes == 0,
                   detail);

            // Every spec section 6.5 field must be present and non-placeholder.
            const RawDecodeDiagnostics& d = result.diag;
            std::snprintf(detail, sizeof(detail),
                "frontend=%s unpack_backend=%s rawspeed_flags=%u "
                "rawspeed_warning_bits=%u sample_model=%d cfa_repeat=%ux%u "
                "gpu_backend=%s raw_unpack_ms=%.2f gpu_process_ms=%.2f total_ms=%.2f",
                raw_frontend_name(d.frontend), raw_backend_name(d.unpack_backend),
                d.rawspeed_flags, d.rawspeed_warning_bits,
                static_cast<int>(d.sample_model), d.cfa_repeat_width,
                d.cfa_repeat_height, raw_gpu_backend_name(d.gpu_backend),
                d.raw_unpack_ms, d.gpu_process_ms, d.total_ms);
            report("observability", s.id.c_str(),
                   d.frontend == kRawFrontendLibRaw &&
                       d.unpack_backend != kRawDecoderBackendUnknown &&
                       d.sample_model == kRawSampleModelCfa &&
                       d.cfa_repeat_width == 2 && d.cfa_repeat_height == 2 &&
                       d.gpu_backend != kRawGpuBackendNone &&
                       d.raw_unpack_ms > 0.0 && d.gpu_process_ms > 0.0 &&
                       d.total_ms >= d.raw_unpack_ms,
                   detail);

            // Byte-level no-drift record for the X-Trans wiring.
            if (rc == kRawSuccess && result.rgba_ptr && result.rgba_size > 0) {
                queueHash(s.id, result, bayer_hash_compared, bayer_hash_all_match);
            }

            if (first_bayer.empty()) first_bayer = s.path;
        } else if (s.expect_layout == "xtrans6x6" && s.expect_error == "kRawSuccess") {
            const bool alpha_ok = rc == kRawSuccess && result.rgba_ptr &&
                alphaAll255(result.rgba_ptr,
                            static_cast<size_t>(result.width) * result.height);
            std::snprintf(detail, sizeof(detail),
                          "class=xtrans6x6 size=%ux%u alpha=%s backend=%s repack=%lld rc=%s",
                          result.width, result.height, alpha_ok ? "255" : "BAD",
                          raw_backend_name(result.diag.unpack_backend),
                          static_cast<long long>(result.diag.raw_repack_bytes),
                          raw_error_name(rc));
            report("", s.id.c_str(),
                   alpha_ok && result.diag.cfa_repeat_width == 6 &&
                       result.diag.cfa_repeat_height == 6 &&
                       result.diag.raw_repack_bytes == 0,
                   detail);

            // Byte-level no-drift gate for the X-Trans (RAF) decode path --
            // the safety net R1/R2 rely on. Same mechanism/convention as the
            // Bayer branch above.
            if (rc == kRawSuccess && result.rgba_ptr && result.rgba_size > 0) {
                queueHash(s.id, result, xtrans_hash_compared, xtrans_hash_all_match);
            }

            if (first_xtrans.empty()) first_xtrans = s.path;
        } else if (s.expect_layout == "linear_rgb" && s.expect_error == "kRawSuccess") {
            // real .x3f corpus case. Same predicate shape as the
            // Bayer/X-Trans success branches; no alpha check duplicated here
            // beyond the pool/size sanity because the synthetic case above
            // already carries the per-component-correctness burden.
            const bool alpha_ok = rc == kRawSuccess && result.rgba_ptr &&
                alphaAll255(result.rgba_ptr,
                            static_cast<size_t>(result.width) * result.height);
            // assert the decoded sample_model instead of
            // printing a hardcoded "class=linear_rgb" literal -- the Bayer
            // branch checks d.sample_model == kRawSampleModelCfa, so the
            // Foveon branch must likewise prove the pipeline saw a linear-RGB
            // frame, not merely that some RGBA of the right size came back.
            const bool model_ok =
                result.diag.sample_model == kRawSampleModelLinearRgb;
            std::snprintf(detail, sizeof(detail),
                          "sample_model=%d size=%ux%u alpha=%s backend=%s repack=%lld rc=%s",
                          static_cast<int>(result.diag.sample_model),
                          result.width, result.height, alpha_ok ? "255" : "BAD",
                          raw_backend_name(result.diag.unpack_backend),
                          static_cast<long long>(result.diag.raw_repack_bytes),
                          raw_error_name(rc));
            report("", s.id.c_str(),
                   alpha_ok && model_ok && result.width > 0 &&
                       result.height > 0 && result.diag.raw_repack_bytes == 0,
                   detail);

            // Byte-level no-drift gate for the Foveon (X3F) decode path -- the
            // safety net R4 relies on. Same mechanism/convention as the Bayer
            // branch above.
            if (rc == kRawSuccess && result.rgba_ptr && result.rgba_size > 0) {
                queueHash(s.id, result, linear_hash_compared, linear_hash_all_match);
            }
            // N1 (Foveon fusion): an unscaled linear-RGB decode took the fused
            // route exactly once. Exact, not >= 1: a second dispatch or a
            // silent fall-back to two-stage are both defects.
            std::snprintf(detail, sizeof(detail), "fused_delta=%llu expect=1 rc=%s",
                          static_cast<unsigned long long>(linear_fused_delta),
                          raw_error_name(rc));
            report("linear-rgb-fused-engaged", s.id.c_str(),
                   rc == kRawSuccess && linear_fused_delta == 1, detail);
            if (first_linear_path.empty()) {
                first_linear_path = s.path;
                first_linear_id = s.id;
                // The fused-ON arm of linear-rgb-fused-ab below: this decode,
                // with the arm's own counter delta and digest.
                first_linear_default_arm.rc = rc;
                first_linear_default_arm.fused_delta = linear_fused_delta;
                // Its digest is the one queued above, read once joined.
            }
        } else if (s.expect_layout == "xtrans6x6") {
            std::snprintf(detail, sizeof(detail), "error=%s want=%s rgba=%s",
                          raw_error_name(rc), s.expect_error.c_str(),
                          result.rgba_ptr ? "NON-NULL" : "null");
            report("xtrans-expected-failure", s.id.c_str(),
                   rc != kRawSuccess && result.rgba_ptr == nullptr, detail);
        } else {
            std::snprintf(detail, sizeof(detail), "error=%s want=%s",
                          raw_error_name(rc), s.expect_error.c_str());
            report("expected-failure", s.id.c_str(),
                   rc != kRawSuccess && result.rgba_ptr == nullptr, detail);
        }

        ManifestDecode kept;
        kept.rc = rc;
        kept.result = result;
        kept.fused_xtrans_delta = xtrans_fused_delta;
        if (rc == kRawSuccess && result.rgba_ptr && result.width > 0 && result.height > 0) {
            kept.central_luma =
                centralCropMeanLumaRgba(result.rgba_ptr, result.width, result.height);
        }
        // Moving the vector keeps result.rgba_ptr (and a queued digest's
        // pointer) valid.
        kept.buffer = std::move(buf);
        manifest_decodes[s.path] = std::move(kept);

        // coverage: the release call proved this loop returned every
        // checkout it took. Under caller ownership each `buf` is freed by its
        // own destructor (after the digests are joined below), and the success
        // branches above already assert result.rgba_ptr is non-null while the
        // failure branches assert it is null — so "no output escapes" is still
        // checked, per case rather than by a shared counter.
    }

    for (PendingHash& pending : pending_hashes) {
        recordAndCompareHash(pending.id, pending.digest.get(), record_hashes, baseline,
                             recorded, *pending.compared, *pending.all_match);
    }
    if (!first_linear_id.empty() && recorded.count(first_linear_id) != 0) {
        first_linear_default_arm.sha = recorded[first_linear_id];
    }
    // Only the X-Trans outputs are read again (xtrans-fused-ab); release the rest.
    for (const Sample& s : samples) {
        const auto kept = manifest_decodes.find(s.path);
        if (kept == manifest_decodes.end() || s.expect_layout == "xtrans6x6") continue;
        kept->second.buffer = TestRgbaBuffer(0);
        kept->second.result.rgba_ptr = nullptr;
    }

    // Forced native fallback still completes end to end.
    if (!first_bayer.empty()) {
        RawDevelopParams develop{};
        develop.tone_curve_strength = 1.0f;
        develop.output_space = kRawOutputColorSpaceSrgb;
        RawPipelineResult forced;
        TestRgbaBuffer buf = probeSizedBuffer(first_bayer.c_str());
        const RawErrorCode rc = raw_pipeline_decode_file_forced_into(
            first_bayer.c_str(), develop, RawForcedBackend::kLibRawNative,
            buf.ptr(), buf.size(), forced);
        char detail[200];
        std::snprintf(detail, sizeof(detail), "backend=%s size=%ux%u rc=%s",
                      raw_backend_name(forced.diag.unpack_backend),
                      forced.width, forced.height, raw_error_name(rc));
        // coverage: rgba_ptr != nullptr becomes the stronger
        // rgba_ptr == buf.ptr() — the decode used the caller's buffer, so no
        // pool allocation happened behind it.
        report("forced-fallback", "first_bayer",
               rc == kRawSuccess && forced.rgba_ptr == buf.ptr() &&
                   forced.diag.unpack_backend == kRawDecoderBackendLibRawNative,
               detail);
    }

    // The DNG route must still work through the routing entry point, unchanged.
    //
    // Was the legacy allocating RAW C ABI entry vs the legacy allocating
    // DNG C ABI entry, both of which allocated from the native RGBA pool and are
    // deleted by this work package. The PROPERTY under test is unchanged and is what the case name
    // says: handing a DNG to the ROUTING entry must delegate to the DNG
    // pipeline and produce the same extent as driving that pipeline directly.
    // Now the routing entry is ceyx_decode_into_buffer (it performs the
    // route detection the legacy RAW entry used to perform), and the direct
    // DNG entry is dng_pipeline_decode_to_rgb_into. Both write into buffers
    // this test owns; nothing is released to any pool (invariant I1).
    {
        const char* kDngPath = "image_samples/lossless_dng_sample.dng";
        char detail[200];

        // Direct DNG pipeline, and the extent both sides must agree on.
        DngPipelineResult probe;
        std::shared_ptr<DngParsedHeader> parsedHeader;
        bool ok = dng_pipeline_probe_output_size(kDngPath, 0, probe, &parsedHeader) &&
                  probe.error_code == 0 && probe.width != 0 && probe.height != 0;
        int rawW = -1, rawH = -1, dngW = -1, dngH = -1;
        if (ok) {
            const size_t need =
                static_cast<size_t>(probe.width) * probe.height * 4;
            TestRgbaBuffer dngBuf(need);
            TestRgbaBuffer rawBuf(need);

            DngPipelineResult direct;
            const bool dngOk =
                dng_pipeline_decode_to_rgb_into(kDngPath, 0, dngBuf.ptr(),
                                                dngBuf.size(), direct,
                                                std::move(parsedHeader)) &&
                direct.error_code == 0 && direct.rgba_ptr == dngBuf.ptr();
            if (dngOk) { dngW = static_cast<int>(direct.width);
                         dngH = static_cast<int>(direct.height); }

            // Routing entry: a DNG handed here must be delegated to the DNG
            // pipeline rather than opened as a generic RAW.
            DngResult* viaRouting = ceyx_decode_into_buffer(
                kDngPath, 0, rawBuf.ptr(), rawBuf.size());
            const bool rawOk = viaRouting && viaRouting->error_code == 0 &&
                               viaRouting->rgba_data == rawBuf.ptr();
            if (rawOk) { rawW = viaRouting->width; rawH = viaRouting->height; }
            if (viaRouting) {
                // I1: never let the caller-owned dst reach the free path.
                viaRouting->rgba_data = nullptr;
                dng_free_result(viaRouting);
            }
            ok = dngOk && rawOk && rawW == dngW && rawH == dngH;
        }
        std::snprintf(detail, sizeof(detail), "raw=%dx%d dng=%dx%d",
                      rawW, rawH, dngW, dngH);
        report("dng-delegation", nullptr, ok, detail);
    }

    // Forced native fallback on X-Trans too. The decode is kept: it is also the
    // native side of xtrans-cross-backend for this file.
    RawErrorCode forced_native_xtrans_rc = kRawErrKernelFailed;
    RawPipelineResult forced_native_xtrans;
    TestRgbaBuffer forced_native_xtrans_buffer(0);
    if (!first_xtrans.empty()) {
        RawDevelopParams develop{};
        develop.tone_curve_strength = 1.0f;
        develop.output_space = kRawOutputColorSpaceSrgb;
        RawPipelineResult& forced = forced_native_xtrans;
        forced_native_xtrans_buffer = probeSizedBuffer(first_xtrans.c_str());
        TestRgbaBuffer& buf = forced_native_xtrans_buffer;
        const RawErrorCode rc = raw_pipeline_decode_file_forced_into(
            first_xtrans.c_str(), develop, RawForcedBackend::kLibRawNative,
            buf.ptr(), buf.size(), forced);
        forced_native_xtrans_rc = rc;
        char detail[200];
        std::snprintf(detail, sizeof(detail), "backend=%s size=%ux%u rc=%s",
                      raw_backend_name(forced.diag.unpack_backend),
                      forced.width, forced.height, raw_error_name(rc));
        report("xtrans-forced-fallback", "first_xtrans",
               rc == kRawSuccess && forced.rgba_ptr == buf.ptr() &&
                   forced.diag.unpack_backend == kRawDecoderBackendLibRawNative,
               detail);
    } else {
        test_report::reportSkip("RawE2E", "xtrans-forced-fallback", "no-xtrans-sample");
    }

    // Every non-production class must route to kRawErrLayoutUnsupported, and
    // none of them may reach a kernel. Synthetic inputs, so this runs even when
    // no exotic sample file is on disk.
    {
        struct Case { const char* name; RawSampleModel model; uint32_t comps;
                      uint32_t repeat_w; uint32_t repeat_h; };
        // linear_rgb is a PRODUCTION class since the X3F route landed, so it
        // no longer belongs in the "must route to kRawErrLayoutUnsupported"
        // sweep. It only kept passing here because this synthetic frame is
        // stride-2/planar and rejected by the linear-RGB shape rules, not
        // because the class is unsupported -- the assertion's meaning had
        // drifted. Its real coverage is the linear-rgb-synthetic case below.
        const Case cases[] = {
            {"monochrome",   kRawSampleModelMonochrome,   1, 0, 0},
            {"linear_ycbcr", kRawSampleModelLinearYCbCr,  3, 0, 0},
            {"other_cfa",    kRawSampleModelCfa,          1, 4, 4},
            {"layered",      kRawSampleModelLayered,      3, 0, 0},
            {"multi_frame",  kRawSampleModelMultiFrame,   1, 0, 0},
        };

        static uint16_t storage[64 * 48];
        static RawColorKey quad[16];
        for (int i = 0; i < 16; ++i) {
            const int qr = (i / 4) / 2, qc = (i % 4) / 2;
            quad[i] = (qr == 0 && qc == 0) ? kRawColorKeyRed
                    : (qr == 1 && qc == 1) ? kRawColorKeyBlue : kRawColorKeyGreen;
        }

        for (const Case& kase : cases) {
            RawPlaneView plane{};
            plane.data = storage;
            plane.byte_size = sizeof(storage);
            plane.width = 64; plane.height = 48;
            plane.row_stride_bytes = 128; plane.pixel_stride_bytes = 2;

            RawGpuInput in{};
            in.planes = &plane; in.plane_count = 1;
            in.layout.sample_model = kase.model;
            in.layout.sample_type = kRawSampleTypeU16;
            in.layout.plane_count = 1;
            in.layout.components_per_pixel = kase.comps;
            in.layout.cfa_repeat_width = kase.repeat_w;
            in.layout.cfa_repeat_height = kase.repeat_h;
            in.layout.cfa_pattern = kase.repeat_w ? quad : nullptr;
            in.layout.cfa_pattern_count = kase.repeat_w ? 16 : 0;
            in.active_area = RawRect{0, 0, 64, 48};
            in.default_crop = RawRect{0, 0, 64, 48};
            in.black.repeat_width = 1; in.black.repeat_height = 1;
            in.black.values[0] = 512.0f;
            for (int i = 0; i < 4; ++i) {
                in.white_level[i] = 16383.0f;
                in.as_shot_neutral[i] = 1.0f;
            }
            in.camera_to_pcs.valid = 1;
            in.camera_to_pcs.out_rows = 3; in.camera_to_pcs.in_cols = 3;
            for (int i = 0; i < 9; ++i) in.camera_to_pcs.m[i] = (i % 4 == 0) ? 1.0f : 0.0f;

            RawDevelopParams develop{};
            develop.tone_curve_strength = 1.0f;
            develop.output_space = kRawOutputColorSpaceSrgb;
            RawPipelineResult out;
            // the class is refused before any output is written, so the
            // caller buffer is minimal — it exists to keep this call off the
            // pool route, not to receive pixels.
            TestRgbaBuffer buf(4);
            const RawErrorCode rc = raw_pipeline_decode_to_rgba_into(
                in, develop, buf.ptr(), buf.size(), out);

            char detail[200];
            std::snprintf(detail, sizeof(detail), "class=%s error=%s rgba=%s",
                          kase.name, raw_error_name(rc),
                          out.rgba_ptr ? "NON-NULL" : "null");
            report("layout-routing", nullptr,
                   rc == kRawErrLayoutUnsupported && out.rgba_ptr == nullptr, detail);
        }
    }

    // Synthetic X-Trans product route. No RAF file exists in this checkout, so
    // without this case the X-Trans branch would ship with zero runtime
    // coverage: this is the case that is RED before the branch is wired (the
    // dispatch returned kRawErrLayoutUnsupported for this class) and GREEN
    // after. The tile is the canonical Fujifilm arrangement, i.e. what
    // raw_classify_layout accepts as kRawLayoutClassXTrans6x6.
    {
        const int kW = 72, kH = 48;            // both multiples of the 6x6 tile
        static uint16_t storage[kW * kH];
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                storage[y * kW + x] =
                    static_cast<uint16_t>(600 + ((x * 37 + y * 91) % 9000));
            }
        }
        // Same tile as src/pipeline/raw_contract_validate.cpp's
        // kCanonicalXTrans
        // (R=0, G=1, B=2), spelled with the contract's enum.
        const int tile[36] = {
            1, 1, 0, 1, 1, 2,
            1, 1, 2, 1, 1, 0,
            2, 0, 1, 0, 2, 1,
            1, 1, 2, 1, 1, 0,
            1, 1, 0, 1, 1, 2,
            0, 2, 1, 2, 0, 1,
        };
        static RawColorKey cfa[36];
        for (int i = 0; i < 36; ++i) cfa[i] = static_cast<RawColorKey>(tile[i]);

        RawPlaneView plane{};
        plane.data = storage;
        plane.byte_size = sizeof(storage);
        plane.width = kW; plane.height = kH;
        plane.row_stride_bytes = kW * 2; plane.pixel_stride_bytes = 2;

        RawGpuInput in{};
        in.planes = &plane; in.plane_count = 1;
        in.layout.sample_model = kRawSampleModelCfa;
        in.layout.sample_type = kRawSampleTypeU16;
        in.layout.plane_count = 1;
        in.layout.components_per_pixel = 1;
        in.layout.cfa_repeat_width = 6;
        in.layout.cfa_repeat_height = 6;
        in.layout.cfa_pattern = cfa;
        in.layout.cfa_pattern_count = 36;
        in.active_area = RawRect{0, 0, kW, kH};
        in.default_crop = RawRect{0, 0, kW, kH};
        in.black.repeat_width = 1; in.black.repeat_height = 1;
        in.black.values[0] = 512.0f;
        for (int i = 0; i < 4; ++i) {
            in.white_level[i] = 16383.0f;
            in.as_shot_neutral[i] = 1.0f;
        }
        in.camera_to_pcs.valid = 1;
        in.camera_to_pcs.out_rows = 3; in.camera_to_pcs.in_cols = 3;
        for (int i = 0; i < 9; ++i) in.camera_to_pcs.m[i] = (i % 4 == 0) ? 1.0f : 0.0f;

        RawDevelopParams develop{};
        develop.tone_curve_strength = 1.0f;
        develop.output_space = kRawOutputColorSpaceSrgb;
        RawPipelineResult out;
        // synthetic frame, so the extent is known exactly (no probe, no
        // guess): kW*kH*4 is what this decode must produce.
        TestRgbaBuffer buf(static_cast<size_t>(kW) * kH * 4);
        const RawErrorCode rc = raw_pipeline_decode_to_rgba_into(
            in, develop, buf.ptr(), buf.size(), out);

        const bool alpha_ok = rc == kRawSuccess && out.rgba_ptr &&
            alphaAll255(out.rgba_ptr,
                        static_cast<size_t>(out.width) * out.height);
        // A uniform frame would also satisfy alpha/size, so the output is
        // additionally required to carry more than one distinct RGB value.
        bool varies = false;
        if (rc == kRawSuccess && out.rgba_ptr && out.rgba_size >= 8) {
            for (size_t i = 4; i < out.rgba_size && !varies; i += 4) {
                varies = out.rgba_ptr[i] != out.rgba_ptr[0] ||
                         out.rgba_ptr[i + 1] != out.rgba_ptr[1] ||
                         out.rgba_ptr[i + 2] != out.rgba_ptr[2];
            }
        }
        char detail[240];
        std::snprintf(detail, sizeof(detail),
                      "class=xtrans6x6 size=%ux%u alpha=%s varies=%d "
                      "cfa_repeat=%ux%u rc=%s",
                      out.width, out.height, alpha_ok ? "255" : "BAD",
                      varies ? 1 : 0, out.diag.cfa_repeat_width,
                      out.diag.cfa_repeat_height, raw_error_name(rc));
        report("xtrans-synthetic", nullptr,
               alpha_ok && varies && out.width == static_cast<uint32_t>(kW) &&
                   out.height == static_cast<uint32_t>(kH) &&
                   out.diag.cfa_repeat_width == 6 &&
                   out.diag.cfa_repeat_height == 6,
               detail);
    }

    // synthetic linear-RGB (Foveon X3F) product route. This is the
    // case that is RED before runLinearRgbBranch is wired (the dispatch
    // returned kRawErrLayoutUnsupported for kRawLayoutClassLinearRgb) and
    // GREEN after -- the runtime coverage the real .x3f corpus case
    // complements.
    {
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        RawDecodeDiagnostics diag{};
        const RawErrorCode rc = runSyntheticLinearRgb(rgba, w, h, diag);

        bool alpha_ok = !rgba.empty();
        for (size_t i = 3; alpha_ok && i < rgba.size(); i += 4) {
            if (rgba[i] != 255) alpha_ok = false;
        }
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "class=linear_rgb size=%ux%u bytes=%zu alpha=%s rc=%s",
                      w, h, rgba.size(), alpha_ok ? "255" : "BAD",
                      raw_error_name(rc));
        report("linear-rgb-synthetic", nullptr,
               rc == kRawSuccess && w == kSynthW && h == kSynthH &&
                   rgba.size() == static_cast<size_t>(kSynthW) * kSynthH * 4 &&
                   alpha_ok,
               detail);

        // A size-and-alpha predicate passes on an all-black frame, so assert
        // the pixels carry actual signal AND per-component variation -- the
        // failure mode of a branch that reads component 0 three times.
        unsigned long long sum_r = 0, sum_g = 0, sum_b = 0;
        unsigned nonzero = 0;
        for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
            sum_r += rgba[i]; sum_g += rgba[i + 1]; sum_b += rgba[i + 2];
            if (rgba[i] || rgba[i + 1] || rgba[i + 2]) ++nonzero;
        }
        const size_t pixels = rgba.size() / 4;
        std::snprintf(detail, sizeof(detail),
                      "nonzero=%u/%zu mean_r=%.1f mean_g=%.1f mean_b=%.1f",
                      nonzero, pixels,
                      pixels ? static_cast<double>(sum_r) / pixels : 0.0,
                      pixels ? static_cast<double>(sum_g) / pixels : 0.0,
                      pixels ? static_cast<double>(sum_b) / pixels : 0.0);
        report("linear-rgb-synthetic-pixels", nullptr,
               rc == kRawSuccess && pixels > 0 &&
                   nonzero > pixels / 2 &&
                   sum_r != sum_g && sum_g != sum_b,
               detail);
    }

    // Foveon fusion N1/N2 on the SYNTHETIC frame (needs no corpus file, so it
    // also runs where no .x3f sample can be present): fused ON vs two-stage
    // OFF on the same input in one process.
    {
        std::vector<uint8_t> rgba_on, rgba_off;
        uint32_t w = 0, h = 0;
        RawDecodeDiagnostics diag{};
        const uint64_t c0 = raw_fused_linear_rgb_render_count();
        const RawErrorCode rc_on = runSyntheticLinearRgb(rgba_on, w, h, diag);
        const uint64_t c1 = raw_fused_linear_rgb_render_count();
        RawErrorCode rc_off = kRawErrKernelFailed;
        uint64_t c2 = c1;
        {
            LinearRgbFusionOff off;
            rc_off = runSyntheticLinearRgb(rgba_off, w, h, diag);
            c2 = raw_fused_linear_rgb_render_count();
        }
        const std::string sha_on = sha256Hex(rgba_on.data(), rgba_on.size());
        const std::string sha_off = sha256Hex(rgba_off.data(), rgba_off.size());
        char detail[320];
        std::snprintf(detail, sizeof(detail), "fused_delta=%llu expect=1 rc=%s",
                      static_cast<unsigned long long>(c1 - c0),
                      raw_error_name(rc_on));
        report("linear-rgb-fused-engaged", "synthetic",
               rc_on == kRawSuccess && c1 - c0 == 1, detail);
        std::snprintf(detail, sizeof(detail),
                      "on_delta=%llu off_delta=%llu sha_on=%s sha_off=%s",
                      static_cast<unsigned long long>(c1 - c0),
                      static_cast<unsigned long long>(c2 - c1),
                      sha_on.c_str(), sha_off.c_str());
        report("linear-rgb-fused-ab", "synthetic",
               rc_on == kRawSuccess && rc_off == kRawSuccess &&
                   !rgba_on.empty() && c1 - c0 == 1 && c2 - c1 == 0 &&
                   sha_on == sha_off,
               detail);
    }

    // Foveon fusion N2 on a REAL .x3f (fused ON vs two-stage OFF, same file,
    // same binary) and N3 (a sized decode stays two-stage, R-3).
    if (first_linear_path.empty()) {
        std::printf("[RawE2E] SKIP linear-rgb-fused-ab (no linear-RGB sample "
                    "present)\n");
    } else {
        // The fused-ON arm is the manifest-loop decode of this file: same entry,
        // same develop parameters, counter delta taken around that decode.
        const LinearRgbDecodeArm& on = first_linear_default_arm;
        LinearRgbDecodeArm off;
        {
            LinearRgbFusionOff guard;
            off = decodeLinearRgbArm(first_linear_path, 0);
        }
        char detail[320];
        std::snprintf(detail, sizeof(detail),
                      "on_delta=%llu off_delta=%llu sha_on=%s sha_off=%s",
                      static_cast<unsigned long long>(on.fused_delta),
                      static_cast<unsigned long long>(off.fused_delta),
                      on.sha.c_str(), off.sha.c_str());
        report("linear-rgb-fused-ab", first_linear_id.c_str(),
               on.rc == kRawSuccess && off.rc == kRawSuccess &&
                   !on.sha.empty() && on.fused_delta == 1 &&
                   off.fused_delta == 0 && on.sha == off.sha,
               detail);

        const LinearRgbDecodeArm sized = decodeLinearRgbArm(first_linear_path, 1024);
        std::snprintf(detail, sizeof(detail),
                      "max_long_edge=1024 fused_delta=%llu expect=0 rc=%s",
                      static_cast<unsigned long long>(sized.fused_delta),
                      raw_error_name(sized.rc));
        report("linear-rgb-sized-two-stage", first_linear_id.c_str(),
               sized.rc == kRawSuccess && sized.fused_delta == 0, detail);
    }

    // The validator blesses a canonical tile whose
    // green sites are spelled kRawColorKeyFujiGreen (7) - see
    // tests/test_raw_layout_contract.cpp:258-270 - but the X-Trans kernel only
    // tests channels {0,1,2}, so before the fix key 7 matched nothing and the
    // green plane collapsed. The predicate is byte-for-byte equality with the
    // plain-Green spelling of the SAME arrangement: strictly stronger than
    // "green is non-zero" and with no threshold to tune. FujiGreen IS green at
    // 6x6 (the S4 carve-out), so the two descriptors denote the same image and
    // any difference at all is a defect.
    {
        RawColorKey fuji_tile[36];
        for (int i = 0; i < 36; ++i) {
            fuji_tile[i] = (kCanonicalTile[i] == kRawColorKeyGreen)
                               ? kRawColorKeyFujiGreen
                               : kCanonicalTile[i];
        }

        std::vector<uint8_t> plain_rgba, fuji_rgba;
        uint32_t pw = 0, ph = 0, fw = 0, fh = 0;
        RawDecodeDiagnostics pdiag{}, fdiag{};
        const RawErrorCode plain_rc =
            runSyntheticXTrans(kCanonicalTile, plain_rgba, pw, ph, pdiag);
        const RawErrorCode fuji_rc =
            runSyntheticXTrans(fuji_tile, fuji_rgba, fw, fh, fdiag);

        size_t diff_bytes = 0;
        const size_t common = plain_rgba.size() < fuji_rgba.size()
                                  ? plain_rgba.size() : fuji_rgba.size();
        for (size_t i = 0; i < common; ++i) {
            if (plain_rgba[i] != fuji_rgba[i]) ++diff_bytes;
        }
        diff_bytes += (plain_rgba.size() > fuji_rgba.size()
                           ? plain_rgba.size() - fuji_rgba.size()
                           : fuji_rgba.size() - plain_rgba.size());

        // Reported so a regression says WHY, not just that it differs: the
        // known failure mode is a green plane of zeros.
        double green_mean = 0.0;
        if (!fuji_rgba.empty()) {
            double sum = 0.0;
            size_t n = 0;
            for (size_t i = 1; i < fuji_rgba.size(); i += 4) { sum += fuji_rgba[i]; ++n; }
            green_mean = n ? sum / static_cast<double>(n) : 0.0;
        }

        char detail[240];
        std::snprintf(detail, sizeof(detail),
                      "plain_rc=%s fuji_rc=%s bytes=%zu/%zu diff_bytes=%zu "
                      "fuji_green_mean=%.2f",
                      raw_error_name(plain_rc), raw_error_name(fuji_rc),
                      plain_rgba.size(), fuji_rgba.size(), diff_bytes, green_mean);
        report("xtrans-fujigreen-equivalence", nullptr,
               plain_rc == kRawSuccess && fuji_rc == kRawSuccess &&
                   !plain_rgba.empty() && plain_rgba.size() == fuji_rgba.size() &&
                   diff_bytes == 0,
               detail);
    }

    // X-Trans fusion (2026-10-02): xtrans-fused-ab. SYNTHETIC, so it can never
    // SKIP. For each of the 6 diagonal phase shifts of the canonical tile (the
    // shifts test_raw_xtrans_kernel uses; the validator accepts all 36) and
    // each output format: decode A with the default route must move the fused
    // X-Trans counter by exactly 1; decode B under DNG_RAW_FUSED_XTRANS_RENDER=0
    // must move it by exactly 0; A and B must agree within
    // kXTransFusedAbMaxAbs. Exactness of the counter is what distinguishes
    // "the fused kernel produced these bytes" from "fusion silently stopped
    // engaging and the two-stage path produced them" -- both are byte-green.
    {
        const int32_t formats[2] = {0, kCeyxOutputFormatYuv420};
        const char* format_names[2] = {"rgba8", "yuv420"};
        for (int shift = 0; shift < 6; ++shift) {
            RawColorKey shifted_tile[36];
            for (int row = 0; row < 6; ++row) {
                for (int col = 0; col < 6; ++col) {
                    shifted_tile[row * 6 + col] =
                        kCanonicalTile[((row + shift) % 6) * 6 + ((col + shift) % 6)];
                }
            }
            for (int f = 0; f < 2; ++f) {
                std::vector<uint8_t> fused_bytes, two_stage_bytes;
                uint32_t fused_w = 0, fused_h = 0, two_stage_w = 0, two_stage_h = 0;
                RawDecodeDiagnostics fused_diag{}, two_stage_diag{};
                const uint64_t count_before = raw_fused_xtrans_render_count();
                const RawErrorCode fused_rc = runSyntheticXTrans(
                    shifted_tile, fused_bytes, fused_w, fused_h, fused_diag, formats[f]);
                const uint64_t count_after_fused = raw_fused_xtrans_render_count();
                RawErrorCode two_stage_rc = kRawErrKernelFailed;
                uint64_t count_after_two_stage = count_after_fused;
                {
                    XTransFusionOff fusion_off;
                    two_stage_rc = runSyntheticXTrans(
                        shifted_tile, two_stage_bytes, two_stage_w, two_stage_h,
                        two_stage_diag, formats[f]);
                    count_after_two_stage = raw_fused_xtrans_render_count();
                }
                const uint64_t fused_delta = count_after_fused - count_before;
                const uint64_t two_stage_delta = count_after_two_stage - count_after_fused;
                const AbByteComparison cmp = compareAbBytes(
                    fused_bytes.data(), fused_bytes.size(),
                    two_stage_bytes.data(), two_stage_bytes.size());
                char id[64];
                std::snprintf(id, sizeof(id), "shift=%d/%s", shift, format_names[f]);
                char detail[320];
                std::snprintf(detail, sizeof(detail),
                              "fused_rc=%s two_stage_rc=%s fused_delta=%llu(expect 1) "
                              "two_stage_delta=%llu(expect 0) bytes=%zu/%zu "
                              "diff_bytes=%zu max_abs=%d bound=%d",
                              raw_error_name(fused_rc), raw_error_name(two_stage_rc),
                              static_cast<unsigned long long>(fused_delta),
                              static_cast<unsigned long long>(two_stage_delta),
                              fused_bytes.size(), two_stage_bytes.size(),
                              cmp.diff_bytes, cmp.max_abs, kXTransFusedAbMaxAbs);
                ++checked;
                report("xtrans-fused-ab", id,
                       fused_rc == kRawSuccess && two_stage_rc == kRawSuccess &&
                           fused_delta == 1 && two_stage_delta == 0 &&
                           cmp.same_size && cmp.max_abs <= kXTransFusedAbMaxAbs,
                       detail);
            }
        }

        // Corpus lane (rgba8): every X-Trans sample expected to decode. SKIP
        // only when the file is absent (corpus is gitignored).
        for (const Sample& s : samples) {
            if (s.expect_layout != "xtrans6x6" || s.expect_error != "kRawSuccess") continue;
            if (!fileExists(s.path)) {
                std::printf("[RawE2E] SKIP %s xtrans-fused-ab (missing file)\n", s.id.c_str());
                continue;
            }
            RawDevelopParams develop{};
            develop.tone_curve_strength = 1.0f;
            develop.output_space = kRawOutputColorSpaceSrgb;
            // Arm A (fused, default route) is the manifest-loop decode of this
            // file, its counter delta taken around that decode alone.
            const auto kept = manifest_decodes.find(s.path);
            const bool have_fused = kept != manifest_decodes.end();
            const RawErrorCode fused_rc = have_fused ? kept->second.rc : kRawErrKernelFailed;
            RawPipelineResult fused_result;
            if (have_fused) fused_result = kept->second.result;
            const uint64_t fused_delta = have_fused ? kept->second.fused_xtrans_delta : 0;
            TestRgbaBuffer two_stage_buffer = probeSizedBuffer(s.path.c_str());
            RawPipelineResult two_stage_result;
            const uint64_t count_before_two_stage = raw_fused_xtrans_render_count();
            RawErrorCode two_stage_rc = kRawErrKernelFailed;
            uint64_t count_after_two_stage = count_before_two_stage;
            {
                XTransFusionOff fusion_off;
                two_stage_rc = raw_pipeline_decode_file_into(
                    s.path.c_str(), develop, two_stage_buffer.ptr(),
                    two_stage_buffer.size(), two_stage_result);
                count_after_two_stage = raw_fused_xtrans_render_count();
            }
            const uint64_t two_stage_delta = count_after_two_stage - count_before_two_stage;
            const AbByteComparison cmp = compareAbBytes(
                fused_result.rgba_ptr, fused_rc == kRawSuccess ? fused_result.rgba_size : 0,
                two_stage_result.rgba_ptr,
                two_stage_rc == kRawSuccess ? two_stage_result.rgba_size : 0);
            char id[96];
            std::snprintf(id, sizeof(id), "%s/rgba8", s.id.c_str());
            char detail[320];
            std::snprintf(detail, sizeof(detail),
                          "fused_rc=%s two_stage_rc=%s fused_delta=%llu(expect 1) "
                          "two_stage_delta=%llu(expect 0) bytes=%zu/%zu "
                          "diff_bytes=%zu max_abs=%d bound=%d",
                          raw_error_name(fused_rc), raw_error_name(two_stage_rc),
                          static_cast<unsigned long long>(fused_delta),
                          static_cast<unsigned long long>(two_stage_delta),
                          static_cast<size_t>(fused_result.rgba_size),
                          static_cast<size_t>(two_stage_result.rgba_size),
                          cmp.diff_bytes, cmp.max_abs, kXTransFusedAbMaxAbs);
            ++checked;
            report("xtrans-fused-ab", id,
                   fused_rc == kRawSuccess && two_stage_rc == kRawSuccess &&
                       fused_delta == 1 && two_stage_delta == 0 &&
                       cmp.same_size && cmp.max_abs <= kXTransFusedAbMaxAbs,
                   detail);
        }
    }

    // The other half of the canonical-tile case: a colour key the kernel has no channel for
    // must be REJECTED, never silently dropped. kRawColorKeyWhite (6) is an
    // RGBW key, meaningless in a 6x6 X-Trans tile. This is a regression guard,
    // not a red: the validator may already reject it today, and either rejecter
    // satisfies the contract as long as nothing reaches a kernel.
    {
        RawColorKey bad_tile[36];
        for (int i = 0; i < 36; ++i) bad_tile[i] = kCanonicalTile[i];
        bad_tile[14] = kRawColorKeyWhite;

        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        RawDecodeDiagnostics diag{};
        const RawErrorCode rc = runSyntheticXTrans(bad_tile, rgba, w, h, diag);
        char detail[200];
        std::snprintf(detail, sizeof(detail), "error=%s rgba=%s",
                      raw_error_name(rc), rgba.empty() ? "null" : "NON-NULL");
        report("xtrans-bad-colorkey-rejected", nullptr,
               rc == kRawErrLayoutUnsupported && rgba.empty(), detail);
    }

    // Round-6 nit N2: the xtrans-synthetic predicate above (rc, size, alpha,
    // varies) provably cannot tell a wrong-phase tile from the right one - the
    // reviewer's probe changed 3806 of 13824 output bytes by shifting the tile
    // and every assertion still passed.
    // These eight coordinates are asserted EXACTLY, which is what makes a
    // phase-permuting but otherwise total kernel defect fail loudly. The
    // coordinates were fixed before the values were read;
    // the values are golden
    // constants, and their discriminating power is demonstrated, not assumed,
    // by a one-off probe re-evaluating this same assertion
    // against the shifted-tile counterfactual.
    {
        struct PixelExpectation { int x, y; uint8_t r, g, b, a; };
        // Golden values; the discrimination probe reads the same set.
        static const PixelExpectation kExpect[] = {
            // RE-RECORDED 2026-08-28 for Stage 1b (tone parity: ACR3 contrast
            // curve concatenated onto the exposure tone, plus the Shadows black
            // lift). ALL EIGHT moved this time, and that is correct: a tone curve
            // is a single monotonic mapping applied identically to every channel,
            // so unlike Stage 1's matrix fix it MUST move neutral pixels too.
            //
            // The direction check for a tone change is therefore not "neutrals
            // stay put" but "neutrals stay NEUTRAL", and they do, exactly:
            //   (35,23) 129,129,129 -> 180,180,180   (perfectly neutral, brighter)
            //   (36,24) 130,131,131 -> 182,183,183   (channel spread preserved)
            // Every value increased monotonically, matching the measured p95 luma
            // move of 122.3 -> 171.4 on the approved probe render.
            //
            // Previous values, for reference (Stage 1, matrix only):
            //   64,66,66 / 69,67,66 / 69,68,69 / 67,70,70 / 72,70,70 / 69,73,72
            //   129,129,129 / 130,131,131
            {6,  6,   75,  78,  78, 255},
            {7,  6,   83,  79,  79, 255},
            {8,  6,   83,  82,  84, 255},
            {6,  7,   81,  84,  85, 255},
            {7,  7,   88,  85,  86, 255},
            {8,  7,   84,  90,  88, 255},
            {35, 23, 180, 180, 180, 255},
            {36, 24, 182, 183, 183, 255},
        };

        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        RawDecodeDiagnostics diag{};
        const RawErrorCode rc = runSyntheticXTrans(kCanonicalTile, rgba, w, h, diag);

        if (record_pixels) {
            std::printf("[RawE2E] RECORD xtrans-synthetic-pixels rc=%s %ux%u\n",
                        raw_error_name(rc), w, h);
            for (const PixelExpectation& e : kExpect) {
                const size_t at = (static_cast<size_t>(e.y) * w + e.x) * 4;
                if (at + 3 >= rgba.size()) continue;
                std::printf("            {%2d, %2d, %3u, %3u, %3u, %3u},\n",
                            e.x, e.y, rgba[at], rgba[at + 1], rgba[at + 2],
                            rgba[at + 3]);
            }
        }

        int mismatches = 0;
        char first_bad[120] = "none";
        if (rc == kRawSuccess && w == kSynthW && h == kSynthH) {
            for (const PixelExpectation& e : kExpect) {
                const size_t at = (static_cast<size_t>(e.y) * w + e.x) * 4;
                if (at + 3 >= rgba.size()) { ++mismatches; continue; }
                if (rgba[at] != e.r || rgba[at + 1] != e.g ||
                    rgba[at + 2] != e.b || rgba[at + 3] != e.a) {
                    if (mismatches == 0) {
                        std::snprintf(first_bad, sizeof(first_bad),
                                      "(%d,%d) got=%u,%u,%u,%u want=%u,%u,%u,%u",
                                      e.x, e.y, rgba[at], rgba[at + 1],
                                      rgba[at + 2], rgba[at + 3],
                                      e.r, e.g, e.b, e.a);
                    }
                    ++mismatches;
                }
            }
        } else {
            mismatches = static_cast<int>(sizeof(kExpect) / sizeof(kExpect[0]));
        }

        char detail[220];
        std::snprintf(detail, sizeof(detail),
                      "rc=%s checked=%zu mismatches=%d first=%s",
                      raw_error_name(rc),
                      sizeof(kExpect) / sizeof(kExpect[0]), mismatches, first_bad);
        report("xtrans-synthetic-pixels", nullptr,
               rc == kRawSuccess && mismatches == 0, detail);
    }

    // A corrupted X-Trans pattern must fail explicitly, not render garbage.
    if (!first_xtrans.empty()) {
        LibRawFrontendContext ctx;
        if (ctx.open_and_unpack(first_xtrans.c_str()) == kRawSuccess) {
            LibRawGpuInputAdapter adapter;
            RawGpuInput in{};
            RawDevelopParams dev{};
            char reason[256] = {0};
            adapter.build(ctx, &in, &dev, reason, sizeof(reason));

            RawColorKey corrupted[36];
            for (int i = 0; i < 36; ++i) corrupted[i] = in.layout.cfa_pattern[i];
            corrupted[7] = kRawColorKeyUnknown;
            in.layout.cfa_pattern = corrupted;

            RawPipelineResult out;
            // refused at layout validation, before any output write.
            TestRgbaBuffer buf(4);
            const RawErrorCode rc = raw_pipeline_decode_to_rgba_into(
                in, dev, buf.ptr(), buf.size(), out);
            char detail[160];
            std::snprintf(detail, sizeof(detail), "error=%s rgba=%s",
                          raw_error_name(rc), out.rgba_ptr ? "NON-NULL" : "null");
            report("bad-cfa-explicit-failure", nullptr,
                   rc == kRawErrLayoutUnsupported && out.rgba_ptr == nullptr, detail);
        }
    } else {
        test_report::reportSkip("RawE2E", "bad-cfa-explicit-failure", "no-xtrans-sample");
    }

    // The Bayer route must not have moved a single byte. The per-sample `hash`
    // lines above are the evidence; this is the named aggregate verdict.
    if (!record_hashes) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "compared=%d all_match=%d",
                      bayer_hash_compared, bayer_hash_all_match ? 1 : 0);
        if (bayer_hash_compared == 0) {
            test_report::reportSkip("RawE2E", "bayer-unchanged", "no-baselined-bayer-sample", detail);
        } else {
            report("bayer-unchanged", nullptr, bayer_hash_all_match, detail);
        }

        std::snprintf(detail, sizeof(detail), "compared=%d all_match=%d",
                      xtrans_hash_compared, xtrans_hash_all_match ? 1 : 0);
        if (xtrans_hash_compared == 0) {
            test_report::reportSkip("RawE2E", "xtrans-unchanged", "no-baselined-xtrans-sample", detail);
        } else {
            report("xtrans-unchanged", nullptr, xtrans_hash_all_match, detail);
        }

        std::snprintf(detail, sizeof(detail), "compared=%d all_match=%d",
                      linear_hash_compared, linear_hash_all_match ? 1 : 0);
        if (linear_hash_compared == 0) {
            test_report::reportSkip("RawE2E", "linear-rgb-unchanged", "no-baselined-foveon-sample", detail);
        } else {
            report("linear-rgb-unchanged", nullptr, linear_hash_all_match,
                   detail);
        }
    }

    // --- cross-backend consistency ----------
    // A new RawSpeed3 pin can regress a format by claiming a file it decodes
    // WORSE. Decoding the same file through both backends and comparing the
    // RGBA is the only check that sees that; "it decoded" does not.
    for (const Sample& s : samples) {
        if (s.expect_layout != "xtrans6x6" || s.expect_error != "kRawSuccess") continue;
        if (!fileExists(s.path.c_str())) {
            test_report::reportSkip("RawE2E", ("xtrans-cross-backend " + s.id).c_str(), "missing-file");
            continue;
        }

        RawDevelopParams develop{};
        develop.exposure_ev = 0.0f;
        develop.tone_curve_strength = 1.0f;
        develop.output_space = kRawOutputColorSpaceSrgb;
        develop.max_output_long_edge = 0;

        RawPipelineResult rs{};
        // two SEPARATE caller buffers — the whole point of this case is to
        // compare two decodes byte for byte, so they must never share storage.
        TestRgbaBuffer rs_buf = probeSizedBuffer(s.path.c_str());
        const RawErrorCode rs_rc = raw_pipeline_decode_file_forced_into(
            s.path.c_str(), develop, RawForcedBackend::kRawSpeed3,
            rs_buf.ptr(), rs_buf.size(), rs);

        if (rs_rc != kRawSuccess) {
            // Not a pass. A body RawSpeed3 declines is a legitimate outcome,
            // but it is named, with its error code, so it can never be read
            // as a green cell.
            char skip_detail[160];
            std::snprintf(skip_detail, sizeof(skip_detail), "rs=%s", raw_error_name(rs_rc));
            test_report::reportSkip("RawE2E", ("xtrans-cross-backend " + s.id).c_str(),
                                    "rawspeed3-declined", skip_detail);
            continue;
        }

        // Hardening (found by running this gate):
        // LibRaw's single unpack() call falls back to native SILENTLY inside
        // itself when RawSpeed3 declines, even under RawForcedBackend::kRawSpeed3
        // -- the "forced" flags only change what LibRaw offers to try, never
        // guarantee it succeeds (src/decoders/unpack.cpp:112-222). Comparing two
        // results that BOTH actually came from libraw_native would print PASS
        // with identical=1 while proving nothing about cross-backend agreement --
        // exactly the vacuous-gate failure mode the r2 review escalated. The
        // frontend's own diagnostics (populated from LIBRAW_WARN_RAWSPEED3_PROCESSED,
        // libraw_frontend.cpp:184-189) are the only way to see which decoder
        // actually produced the pixels; check it before trusting the comparison.
        if (rs.diag.unpack_backend != kRawDecoderBackendRawSpeed3) {
            char skip_detail[200];
            std::snprintf(skip_detail, sizeof(skip_detail),
                          "forced kRawSpeed3 request silently fell back to %s inside unpack(), warnings=0x%08x",
                          raw_backend_name(rs.diag.unpack_backend),
                          rs.diag.rawspeed_warning_bits);
            test_report::reportSkip("RawE2E", ("xtrans-cross-backend " + s.id).c_str(),
                                    "rawspeed3-declined", skip_detail);
            continue;
        }

        // The native side. For the first X-Trans file it is the forced-native
        // decode xtrans-forced-fallback already made with these parameters.
        RawPipelineResult nat{};
        RawErrorCode nat_rc = kRawErrKernelFailed;
        TestRgbaBuffer nat_buf(0);
        if (s.path == first_xtrans) {
            nat = forced_native_xtrans;
            nat_rc = forced_native_xtrans_rc;
        } else {
            nat_buf = probeSizedBuffer(s.path.c_str());
            nat_rc = raw_pipeline_decode_file_forced_into(
                s.path.c_str(), develop, RawForcedBackend::kLibRawNative,
                nat_buf.ptr(), nat_buf.size(), nat);
        }
        if (nat_rc != kRawSuccess) {
            char skip_detail[160];
            std::snprintf(skip_detail, sizeof(skip_detail), "rs=%s nat=%s",
                          raw_error_name(rs_rc), raw_error_name(nat_rc));
            test_report::reportSkip("RawE2E", ("xtrans-cross-backend " + s.id).c_str(),
                                    "native-failed", skip_detail);
            continue;
        }

        char detail[256];
        if (rs.width != nat.width || rs.height != nat.height ||
            rs.rgba_size != nat.rgba_size) {
            std::snprintf(detail, sizeof(detail),
                          "rs=%ux%u nat=%ux%u size %zu vs %zu",
                          rs.width, rs.height, nat.width, nat.height,
                          rs.rgba_size, nat.rgba_size);
            report("xtrans-cross-backend dimensions", s.id.c_str(), false, detail);
            continue;
        }

        // Byte-identity first: it is the strongest outcome and costs one memcmp.
        const bool identical =
            std::memcmp(rs.rgba_ptr, nat.rgba_ptr, rs.rgba_size) == 0;

        double sum_sq = 0.0;
        unsigned max_abs = 0;
        for (size_t i = 0; i < rs.rgba_size; ++i) {
            const int d = static_cast<int>(rs.rgba_ptr[i]) -
                          static_cast<int>(nat.rgba_ptr[i]);
            const unsigned a = static_cast<unsigned>(d < 0 ? -d : d);
            if (a > max_abs) max_abs = a;
            sum_sq += static_cast<double>(d) * static_cast<double>(d);
        }
        const double mse = sum_sq / static_cast<double>(rs.rgba_size);
        const double psnr = (mse <= 0.0) ? 999.0
                                         : 10.0 * std::log10((255.0 * 255.0) / mse);

        std::snprintf(detail, sizeof(detail),
                      "psnr=%.2f max_abs=%u rs=%ux%u nat=%ux%u identical=%d",
                      psnr, max_abs, rs.width, rs.height, nat.width, nat.height,
                      static_cast<int>(identical));
        report("xtrans-cross-backend", s.id.c_str(),
               identical || (psnr >= 99.0 && max_abs <= 1), detail);

        // rs_buf / nat_buf release themselves at scope exit.
    }

    // Case `midgray_pins` replaces both the retired
    // `midgray_within_tolerance` and `midgray_known_deviations`.
    //
    // Reference: user-approved rendering, ruled 2026-09-03 after A/B image
    // review (decision D-10). The LibRaw-oracle +-12% framing is retired --
    // it is a LibRaw-class reference and the user's expectation is
    // camera/Adobe-brighter, so the oracle was measuring against the wrong
    // target.
    // These pins detect drift. They do not validate the rendering: with the
    // oracle retired there is no independent correctness check on these five
    // values. Their job is to make any future change to these renders an
    // attributable, signed decision rather than a silent shift. (The
    // synthetic-underexposure case immediately below is the estimator's only
    // remaining behavioural validation -- these pins validate nothing on
    // their own.)
    //
    // All five values re-measured (RC=0) -- not reused from
    // any prior quote.
    {
        struct MidgrayPin {
            const char* id;
            const char* path;
            double pinned_value;
            const char* comment;
        };
        const MidgrayPin kPins[] = {
            {"local_sony_bayer", "image_samples/raw_sample.arw", 0.371977,
             "sony: user-approved rendering (D-10); pinned to detect drift"},
            {"fuji_xt3_xtrans", "image_samples/raw_corpus/fuji_xt3.raf", 0.661903,
             "xt3: user-approved rendering (D-10); pinned to detect drift"},
            {"fuji_xt5_xtrans", "image_samples/raw_corpus/fuji_xt5.raf", 0.328131,
             "xt5: user-approved rendering (D-10); pinned to detect drift"},
            {"foveon_x3f_linear_2", "image_samples/raw_corpus/sigma_sd_quattro_h_23.x3f",
             0.794617, "foveon_2: user-approved rendering (D-10); pinned to detect drift"},
            {"foveon_x3f_linear", "image_samples/raw_corpus/sigma_sd_quattro_h_19.x3f",
             0.727365,
             // foveon_1: user-approved rendering (D-10). Mechanism, retained
             // as explanation of why ON brightens this file: at ev=0 its
             // top-1% quantile renders to f_lo=0.980946; the output-domain
             // solve closes that 1.9% highlight gap with +0.31 EV, which is
             // what shifts the mid-grey mean here. The no-headroom target
             // (top-1% quantile driven to literal white) is the reason, and
             // target semantics remain parked for revisit with a wider
             // corpus -- see the parking-lot entry "auto-exposure target
             // semantics". Pinned to detect drift.
             "foveon_1: user-approved rendering (D-10); mechanism: solve closes 1.9% "
             "highlight gap with +0.31 EV; pinned to detect drift"},
        };
        for (const auto& t : kPins) {
            if (!fileExists(t.path)) {
                test_report::reportSkip("RawE2E", (std::string("midgray_pins ") + t.id).c_str(), "missing-file");
                continue;
            }
            // The manifest-loop decode of this file: same entry, same develop
            // parameters (tone_curve_strength 1, sRGB, auto_exposure_mode left
            // at its zero-init default, kRawAutoExposureOn -- ON is the
            // user-approved default, decision D-10).
            const auto kept = manifest_decodes.find(t.path);
            const RawErrorCode rc =
                kept != manifest_decodes.end() ? kept->second.rc : kRawErrKernelFailed;
            bool ok = false;
            char detail[320];
            if (rc == kRawSuccess && kept->second.central_luma >= 0.0) {
                const double luma = kept->second.central_luma;
                const double reldiff = std::fabs(luma - t.pinned_value) / t.pinned_value;
                ok = reldiff <= 0.02;
                std::snprintf(detail, sizeof(detail),
                              "ours=%.6f pinned=%.6f reldiff=%.4f (<=0.02 drift band) -- %s",
                              luma, t.pinned_value, reldiff, t.comment);
            } else {
                std::snprintf(detail, sizeof(detail), "decode FAILED rc=%s -- %s",
                              raw_error_name(rc), t.comment);
            }
            report("midgray_pins", t.id, ok, detail);
            ++checked;
        }
    }

    // Exit-gate close acceptance:
    // synthetic-underexposure proof, the estimator's ONLY remaining
    // behavioural validation now that the oracle is retired and the pins
    // above validate nothing on their own (drift detectors only). We hold no
    // genuinely underexposed capture, so this synthetic case is the whole of
    // the evidence for "the estimator does the right thing in the direction
    // it exists for".
    //
    // DELTA form, not absolute (measured against sony first -- see below):
    // auto_exposure_ev is clamped to [0,2], and the clamp hides each real
    // corpus file's TRUE unclamped baseline solve. Probing local_sony_bayer
    // with a real 2^-2 scale gave scaled_ev=1.19, not the naively-expected
    // 2.00 -- backing out the arithmetic showed sony's true unclamped
    // baseline is -0.81 EV (its quantile already sits above the render
    // target before any scaling), so -0.81 + 2.00 = 1.19 exactly, matching
    // measurement. A real file's baseline margin does not cancel in an
    // ABSOLUTE assertion; it exactly cancels in a DELTA one (both endpoints
    // measured in the same run, same chain), which is what this case
    // asserts instead. The unit-level `round_trip_recovers_applied_gain`
    // (native/tests/test_raw_auto_exposure.cpp) already covers the absolute
    // recovery arithmetic against an analytic render_eval stub with a
    // hand-constructed zero baseline; THIS case proves the real chain
    // end-to-end on a real file, where only a delta is well-defined.
    //
    // File+scale pair: foveon_1 (sigma_sd_quattro_h_19.x3f), whose baseline
    // unclamped solve measures +0.314 EV (probe_auto_ev_foveon.cpp) -- safely
    // inside (0,2), not clamp-saturated -- scaled by 2^-1 (true -1 EV, not
    // -2), so the predicted post-scale total (~1.314) also stays inside
    // (0,2) at both ends. This is the only file+scale pair among the 5
    // corpus files with both endpoints provably inside the clamp range (the
    // other four either start clamp-saturated at 0, like sony/foveon_2, or
    // have a large enough positive baseline that even a -1 EV scale would
    // approach or cross the +2 ceiling, like xt3 at +0.774/xt5 at +0.581).
    //
    // Layer choice: raw file bytes are not trivially scalable pre-container-
    // decode (compressed/mosaic-packed), so this scales the closest reachable
    // real samples -- LibRawFrontendContext's own unpacked u16 buffer, in
    // place, between open_and_unpack() and LibRawGpuInputAdapter::build().
    // RawGpuInput::planes[0].data aliases that same buffer (the adapter's
    // ownership contract, libraw_gpu_input_adapter.h), so the scaled samples
    // flow through BOTH the auto-exposure estimator's histogram and the
    // downstream render unmodified -- a true -1 EV synthetic capture, not a
    // post-hoc darkened render.
    //
    // Scaling math: a true -N EV capture only halves the LIGHT-dependent
    // signal -- the sensor's black floor is a physical constant that does
    // not scale with exposure -- so this scales (code - black) by 2^-N and
    // adds black back, not the raw code verbatim (which would also crush the
    // black level and read as near-total clipping downstream, not
    // underexposure; this was tried first on sony and caught before this
    // file). foveon_1 is linear-RGB/interleaved (Foveon), so black is
    // per-COMPONENT (RawGpuInput::component_black[4], indexed by sample
    // position mod components_per_pixel), not the spatial CFA pattern
    // Bayer/X-Trans use.
    {
        const char* path = "image_samples/raw_corpus/sigma_sd_quattro_h_19.x3f";
        if (!fileExists(path)) {
            test_report::reportSkip("RawE2E", "synthetic_underexposure_recovers", "missing-file");
        } else {
            // The baseline render is the manifest-loop decode of this file
            // (same entry, tone_curve_strength 1, sRGB); its central luma was
            // taken from that decode.
            const auto kept = manifest_decodes.find(path);
            const RawErrorCode brc =
                kept != manifest_decodes.end() ? kept->second.rc : kRawErrKernelFailed;

            LibRawFrontendContext ctx;
            const RawErrorCode orc = ctx.open_and_unpack(path);

            bool ok = false;
            char detail[500];
            RawPipelineResult scaled_result{};
            TestRgbaBuffer scaled_buf = probeSizedBuffer(path);
            if (brc == kRawSuccess && kept->second.central_luma >= 0.0 && orc == kRawSuccess) {
                const double baseline_luma = kept->second.central_luma;

                // Baseline (unscaled) adapter build, to measure the
                // baseline auto_exposure_ev in the SAME run/chain (delta
                // endpoint 1) and to resolve component_black for the scaling
                // step below.
                const LibRawRawView& v = ctx.raw_view();
                LibRawGpuInputAdapter probe_adapter;
                RawGpuInput probe_input{};
                RawDevelopParams probe_develop{};
                char probe_reason[256] = {0};
                const RawErrorCode probe_rc = probe_adapter.build(
                    ctx, &probe_input, &probe_develop, probe_reason, sizeof(probe_reason));
                if (probe_rc != kRawSuccess) {
                    std::snprintf(detail, sizeof(detail),
                                  "probe adapter.build FAILED rc=%s reason=%s",
                                  raw_error_name(probe_rc), probe_reason);
                } else {
                    const double baseline_ev = probe_develop.auto_exposure_ev;
                    const uint32_t comps = probe_input.layout.components_per_pixel
                                                ? probe_input.layout.components_per_pixel
                                                : 1;
                    const uint32_t sample_width = v.raw_width * comps;
                    uint16_t* samples =
                        const_cast<uint16_t*>(static_cast<const uint16_t*>(v.plane.data));
                    for (uint32_t y = 0; y < v.raw_height; ++y) {
                        uint8_t* row = reinterpret_cast<uint8_t*>(samples) +
                                       static_cast<int64_t>(y) * v.plane.row_stride_bytes;
                        for (uint32_t x = 0; x < sample_width; ++x) {
                            uint16_t* px = reinterpret_cast<uint16_t*>(
                                row + static_cast<int64_t>(x) * sizeof(uint16_t));
                            const uint32_t comp = x % comps;
                            const float black_val = comp < 4 ? probe_input.component_black[comp]
                                                              : 0.0f;
                            const float signal = static_cast<float>(*px) - black_val;
                            float new_code = black_val + signal * 0.5f;
                            if (new_code < 0.0f) new_code = 0.0f;
                            if (new_code > 65535.0f) new_code = 65535.0f;
                            *px = static_cast<uint16_t>(std::lround(new_code));
                        }
                    }

                    LibRawGpuInputAdapter adapter;
                    RawGpuInput input{};
                    RawDevelopParams scaled_develop{};
                    scaled_develop.tone_curve_strength = 1.0f;
                    scaled_develop.output_space = kRawOutputColorSpaceSrgb;
                    char reason[256] = {0};
                    const RawErrorCode arc =
                        adapter.build(ctx, &input, &scaled_develop, reason, sizeof(reason));
                    if (arc == kRawSuccess) {
                        const RawErrorCode rrc = raw_pipeline_decode_to_rgba_into(
                            input, scaled_develop, scaled_buf.ptr(),
                            scaled_buf.size(), scaled_result);
                        if (rrc == kRawSuccess && scaled_result.rgba_ptr) {
                            const double scaled_luma = centralCropMeanLumaRgba(
                                scaled_result.rgba_ptr, scaled_result.width,
                                scaled_result.height);
                            const double delta_ev =
                                scaled_develop.auto_exposure_ev - baseline_ev;
                            const double ev_diff = std::fabs(delta_ev - 1.0);
                            const double luma_reldiff =
                                std::fabs(scaled_luma - baseline_luma) / baseline_luma;
                            // Rev 2.6 guard: both measured endpoints must be
                            // STRICTLY unclamped (0 < ev < 2). If either
                            // saturates, the delta would silently measure the
                            // [0,2] clamp instead of the estimator and still
                            // look like a clean pass -- the same failure
                            // shape that hid sony's true -0.81 EV baseline
                            // behind a clamped 0.0 reading above.
                            const bool baseline_unclamped =
                                baseline_ev > 0.0 && baseline_ev < 2.0;
                            const bool scaled_unclamped =
                                scaled_develop.auto_exposure_ev > 0.0 &&
                                scaled_develop.auto_exposure_ev < 2.0;
                            ok = ev_diff <= 0.15 && luma_reldiff <= 0.05 &&
                                 baseline_unclamped && scaled_unclamped;
                            std::snprintf(
                                detail, sizeof(detail),
                                "baseline_ev=%.4f (unclamped=%s) scaled_ev=%.4f "
                                "(unclamped=%s) delta_ev=%.4f (want 1.00+-0.15) "
                                "baseline_luma=%.6f scaled_luma=%.6f luma_reldiff=%.4f "
                                "(<=0.05)",
                                baseline_ev, baseline_unclamped ? "true" : "false",
                                scaled_develop.auto_exposure_ev,
                                scaled_unclamped ? "true" : "false", delta_ev, baseline_luma,
                                scaled_luma, luma_reldiff);
                        } else {
                            std::snprintf(detail, sizeof(detail), "scaled render FAILED rc=%s",
                                          raw_error_name(rrc));
                        }
                    } else {
                        std::snprintf(detail, sizeof(detail),
                                      "adapter.build FAILED rc=%s reason=%s",
                                      raw_error_name(arc), reason);
                    }
                }
            } else {
                std::snprintf(detail, sizeof(detail),
                              "setup FAILED baseline_rc=%s frontend_rc=%s", raw_error_name(brc),
                              raw_error_name(orc));
            }
            report("synthetic_underexposure_recovers", "foveon_x3f_linear", ok, detail);
            ++checked;
        }
    }

    // The "pool-leak" case is DELETED with the pool it measured, for the
    // same reason as its twin in test_raw_hardening.cpp. Its property is now
    // unstateable rather than merely unmeasured, and the per-decode
    // rgba_ptr == caller-buffer assertions throughout this suite cover it more
    // tightly than the end-of-run counter did.

    if (record_hashes) {
        char detail[200];
        const bool wrote = writeHashes(hashes_path, recorded);
        std::snprintf(detail, sizeof(detail), "entries=%zu path=%s",
                      recorded.size(), hashes_path);
        report("hash-file", nullptr, wrote, detail);
    }

    if (checked == 0) {
        report("corpus-present", nullptr, false, "no corpus files were present");
    }
    return test_report::finish("RawE2E");
}
