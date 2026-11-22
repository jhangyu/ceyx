/**
 * ---
 * file_summary: "Stage3->4 / Stage2->4 device handoff correctness harness"
 * functions:
 *   - name: "computePsnr8"
 *     description: "Compute uint8 RGB PSNR, returning 999 dB for byte-exact output"
 *     lines: "57-66"
 *   - name: "runDecode"
 *     description: "Decode one DNG through pipeline v2 and retain an owned RGB copy"
 *     lines: "75-88"
 *   - name: "validateContract"
 *     description: "Validate post-Stage4 handoff ON/OFF interleaved RGB contract before PSNR"
 *     lines: "90-134"
 *   - name: "testSample"
 *     description: "Run one handoff ON/OFF sample, enforce contract-first validation, then gate PSNR"
 *     lines: "140-197"
 *   - name: "main"
 *     description: "Run lossless Stage3->4 and lossy Stage2->4 handoff regression samples"
 *     lines: "209-259"
 * ---
 *
 * test_device_handoff.cpp — W5-4 / TD-2: Device handoff path independent test
 *
 * Validates that Stage3→Stage4 device handoff (lossless) and Stage2→Stage4
 * device handoff (lossy) produce bit-identical (PSNR ≥99dB) output compared
 * to the host-copy fallback path. Both paths call the same dng_render_stage4
 * Halide AOT kernel; any difference points to a buffer dim / crop / clamp
 * alignment bug (Gotcha #44, memory.md).
 *
 * Usage:
 *   ./test_device_handoff <lossless_dng> <lossy_dng>
 *
 * Exit codes:
 *   0  ALL PASS  (both samples, both handoff variants ≥99dB)
 *   1  FAIL      (at least one sample failed the PSNR gate or decode error)
 */

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <cstdio>
#include <string>
#include <vector>

// File-descriptor calls for the stderr capture below: one adapter, the same
// behaviour on every platform.
#if defined(_WIN32)
#include <io.h>
#define CAPTURE_DUP _dup
#define CAPTURE_DUP2 _dup2
#define CAPTURE_CLOSE _close
#define CAPTURE_FILENO _fileno
#else
#include <unistd.h>
#define CAPTURE_DUP dup
#define CAPTURE_DUP2 dup2
#define CAPTURE_CLOSE close
#define CAPTURE_FILENO fileno
#endif

#include "dng_pipeline.h"
#include "test_report.h"
#include "test_environment.h"

using namespace std;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static double computePsnr8(const uint8_t* a, const uint8_t* b, size_t n) {
    double mse = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
        mse += d * d;
    }
    if (mse == 0.0) return 999.0;
    mse /= static_cast<double>(n);
    return 10.0 * log10(255.0 * 255.0 / mse);
}

struct DecodeOutput {
    vector<uint8_t> rgb;  // deep copy
    uint32_t width = 0;
    uint32_t height = 0;
    bool ok = false;
};

// ---------------------------------------------------------------------------
// Round 4 review M3 — engagement assertion.
//
// The PSNR gate alone cannot fail on lost engagement: every
// restoreHostStage2() fallback inside runLossyStage2Stage4DeviceHandoff
// (dng_pipeline.cpp) produces output byte-identical to handoff-OFF, i.e. PSNR
// 999.00 dB, which is the gate's PASS value. That is the "unobservable
// configuration" form of a false green, and since test_decode's handoff block
// became a no-op this harness is the only observer left for plan Tasks 6-8.
//
// So: run the handoff-ON decode with DNG_PIPELINE_VERBOSE=1, capture stderr,
// and require exactly one "[Pipeline] Stage2 on device:" line. Exactly one, not
// at least one: two would mean Stage 2 was built twice for a single decode.
// The captured text is echoed back to stderr afterwards so nothing is hidden
// from the matrix driver, which merges stderr into stdout.
// ---------------------------------------------------------------------------

struct StderrCapture {
    // Returns false if the capture could not be set up; callers then run
    // uncaptured and the engagement assert reports the failure.
    bool begin(const char* path) {
        path_ = path;
        fflush(stderr);
        saved_fd_ = CAPTURE_DUP(CAPTURE_FILENO(stderr));
        if (saved_fd_ < 0) return false;
        if (!freopen(path, "w+", stderr)) {
            CAPTURE_CLOSE(saved_fd_);
            saved_fd_ = -1;
            return false;
        }
        active_ = true;
        return true;
    }

    // Restores stderr and returns everything that was written while captured.
    string end() {
        if (!active_) return string();
        fflush(stderr);
        CAPTURE_DUP2(saved_fd_, CAPTURE_FILENO(stderr));
        CAPTURE_CLOSE(saved_fd_);
        saved_fd_ = -1;
        active_ = false;
        string text;
        FILE* fh = fopen(path_.c_str(), "rb");
        if (fh) {
            char buf[4096];
            size_t n = 0;
            while ((n = fread(buf, 1, sizeof(buf), fh)) > 0) text.append(buf, n);
            fclose(fh);
        }
        remove(path_.c_str());
        // Echo through, so captured diagnostics are not swallowed.
        fwrite(text.data(), 1, text.size(), stderr);
        fflush(stderr);
        return text;
    }

    bool active_ = false;
    int saved_fd_ = -1;
    string path_;
};

// Printed once per decode by decodeStages (dng_pipeline.cpp) after
// CeyxNegative::BuildStage2OnDevice, under DNG_PIPELINE_VERBOSE=1. The decode
// has no host Stage 2 any more: a decode that reaches Stage 3/4 without it,
// or that builds Stage 2 twice, fails the engagement count.
static const char* const kStage2OnDeviceMarker = "[Pipeline] Stage2 on device:";

static size_t countOccurrences(const string& haystack, const char* needle) {
    size_t count = 0;
    size_t pos = 0;
    const size_t len = strlen(needle);
    while ((pos = haystack.find(needle, pos)) != string::npos) {
        ++count;
        pos += len;
    }
    return count;
}

static DecodeOutput runDecode(const char* path) {
    // WP5: was dng_pipeline_decode_to_rgb(path, result), whose rgba_ptr came
    // from the native RGBA pool and had to be handed back with
    // released back to that pool. The test now owns its destination, which is the
    // production ownership model. The PSNR assertions below are untouched.
    //
    // A probe failure FAILS the case; it never skips it. A silently skipped
    // case prints the same PASS total as one that executed.
    DngPipelineResult probe;
    if (!dng_pipeline_probe_output_size(path, /*max_dim=*/0, probe) ||
        probe.error_code != 0 || probe.width == 0 || probe.height == 0) {
        cerr << "  [decode FAIL] probe failed error_code=" << probe.error_code
             << " w=" << probe.width << " h=" << probe.height << "\n";
        return {};
    }
    const size_t dst_bytes =
        static_cast<size_t>(probe.width) * static_cast<size_t>(probe.height) * 4;
    std::vector<uint8_t> dst(dst_bytes, 0);

    DngPipelineResult result;
    bool success = dng_pipeline_decode_to_rgb_into(path, /*max_dim=*/0,
                                                   dst.data(), dst.size(),
                                                   result);
    // WP1 phase 3: rgb_ptr is gone — RGB8 output no longer exists. The
    // pipeline always sets rgba_ptr now.
    const uint8_t* src = result.rgba_ptr;
    if (!success || result.error_code != 0 || !src) {
        cerr << "  [decode FAIL] error_code=" << result.error_code << "\n";
        return {};
    }
    // WP5 ownership assertion, replacing the pool release below. The decode
    // must have written into OUR buffer; if it did not, a native allocation
    // happened behind it and the pool-retirement contract is broken.
    if (src != dst.data()) {
        cerr << "  [decode FAIL] rgba_ptr is not the caller's buffer "
                "(a native allocation happened behind the decode)\n";
        return {};
    }
    DecodeOutput out;
    out.width = result.width;
    out.height = result.height;
    {
        // Strip alpha: extract RGB from interleaved RGBA for PSNR comparison.
        const size_t total_px = static_cast<size_t>(result.width) * result.height;
        out.rgb.resize(total_px * 3);
        for (size_t i = 0; i < total_px; ++i) {
            out.rgb[i * 3 + 0] = src[i * 4 + 0];
            out.rgb[i * 3 + 1] = src[i * 4 + 1];
            out.rgb[i * 3 + 2] = src[i * 4 + 2];
        }
    }
    // No release: `dst` is caller-owned and dies with this scope. Releasing it
    // to the pool would be exactly the invariant-I1 violation this campaign
    // exists to make impossible.
    out.ok = true;
    return out;
}

static bool validateContract(
    const DecodeOutput& handoffOut,
    const DecodeOutput& fallbackOut,
    size_t& logicalRgbBytes
) {
    constexpr size_t kPlanes = 3;
    constexpr size_t kPixelSize = sizeof(uint8_t);
    const uint64_t expectedBytes =
        static_cast<uint64_t>(handoffOut.width) *
        static_cast<uint64_t>(handoffOut.height) *
        kPlanes *
        kPixelSize;

    cout << "  [Contract] post-Stage4 handoff ON vs OFF\n";
    cout << "    width=" << handoffOut.width
         << "  height=" << handoffOut.height
         << "  planes=" << kPlanes
         << "  pixelType=uint8"
         << "  pixelSize=" << kPixelSize
         << "  buffer_size=" << handoffOut.rgb.size()
         << "  logical_rgb_bytes=" << expectedBytes
         << "  layout=interleaved RGB\n";

    if (handoffOut.width == 0 || handoffOut.height == 0) {
        cerr << "  [Contract] FAIL: width/height must be non-zero\n";
        return false;
    }
    if (handoffOut.width != fallbackOut.width ||
        handoffOut.height != fallbackOut.height) {
        cerr << "  [Contract] FAIL: width/height mismatch between handoff ON and OFF\n";
        return false;
    }
    if (handoffOut.rgb.size() != fallbackOut.rgb.size()) {
        cerr << "  [Contract] FAIL: buffer size mismatch between handoff ON and OFF\n";
        return false;
    }
    if (handoffOut.rgb.size() < expectedBytes) {
        cerr << "  [Contract] FAIL: buffer size is smaller than interleaved RGB layout\n";
        return false;
    }

    logicalRgbBytes = static_cast<size_t>(expectedBytes);
    cout << "  [Contract] PASS\n";
    return true;
}

// ---------------------------------------------------------------------------
// Per-sample gate
// ---------------------------------------------------------------------------

static bool testSample(
    const char* label,
    const char* path,
    const char* handoffEnvKey,      // e.g. "DNG_STAGE3_STAGE4_DEVICE_HANDOFF"
    double psnrThreshold,           // required ≥ this value
    bool requireEngagement          // M3: assert the deferred path was taken
) {
    cout << "\n[" << label << "] path=" << path << "\n";
    cout << "  handoff_env=" << handoffEnvKey << "\n";

    // --- Run with handoff ENABLED ---
    test_env::set(handoffEnvKey, "1");
    cout << "  [Run] device-handoff ON\n";
    StderrCapture capture;
    bool captureOk = false;
    if (requireEngagement) {
        captureOk = capture.begin("test_device_handoff_engage.log");
    }
    DecodeOutput handoffOut = runDecode(path);
    string capturedStderr;
    if (requireEngagement) {
        capturedStderr = capture.end();
    }
    if (requireEngagement) {
        const size_t engaged = countOccurrences(capturedStderr, kStage2OnDeviceMarker);
        cout << "  [Engagement] \"" << kStage2OnDeviceMarker << "\" lines=" << engaged
             << "  (required: exactly 1)"
             << (captureOk ? "" : "  [capture-setup FAILED]") << "\n";
        if (!captureOk || engaged != 1) {
            cerr << "  [Engagement] FAIL: expected exactly one Stage2 on device "
                    "line, saw " << engaged
                 << (captureOk ? "" : " (stderr capture could not be set up)")
                 << ".\n"
                    "  A silent restoreHostStage2() fallback produces output "
                    "byte-identical to handoff OFF, so the PSNR gate below "
                    "would still read 999 dB. This assertion is what makes "
                    "that observable.\n";
            test_env::unset(handoffEnvKey);
            return false;
        }
        cout << "  [Engagement] PASS\n";
    }
    if (!handoffOut.ok) {
        cerr << "  [FAIL] device-handoff ON decode failed\n";
        test_env::unset(handoffEnvKey);
        return false;
    }
    cout << "    dimensions: " << handoffOut.width << "x" << handoffOut.height
         << "  rgb_bytes=" << handoffOut.rgb.size() << "\n";
    // Each decode is its own timed check (the OFF one includes the gates below).
    test_report::reportDuration("DeviceHandoff", (string(label) + " ON decode").c_str());

    // --- Run with handoff DISABLED ---
    test_env::set(handoffEnvKey, "0");
    cout << "  [Run] device-handoff OFF\n";
    DecodeOutput fallbackOut = runDecode(path);
    if (!fallbackOut.ok) {
        cerr << "  [FAIL] device-handoff OFF decode failed\n";
        test_env::unset(handoffEnvKey);
        return false;
    }
    cout << "    dimensions: " << fallbackOut.width << "x" << fallbackOut.height
         << "  rgb_bytes=" << fallbackOut.rgb.size() << "\n";

    test_env::unset(handoffEnvKey);

    // --- Contract gate: PSNR is invalid until layout compatibility is proven. ---
    size_t logicalRgbBytes = 0;
    if (!validateContract(handoffOut, fallbackOut, logicalRgbBytes)) {
        return false;
    }

    // --- PSNR gate ---
    double psnr = computePsnr8(
        handoffOut.rgb.data(),
        fallbackOut.rgb.data(),
        logicalRgbBytes
    );
    bool passed = psnr >= psnrThreshold;
    cout << "  PSNR(handoff ON vs OFF): " << fixed << setprecision(2) << psnr << " dB  "
         << (passed ? "[PASS]" : "[FAIL]")
         << "  (threshold=" << psnrThreshold << " dB)\n";

    if (!passed) {
        cerr << "  [FAIL] " << label << ": PSNR " << psnr
             << " dB < threshold " << psnrThreshold << " dB\n";
    }
    test_report::reportDuration("DeviceHandoff", (string(label) + " OFF decode and PSNR").c_str());
    return passed;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

static void printUsage(const char* prog) {
    cerr << "Usage: " << prog << " <lossless_dng> <lossy_dng>\n";
    cerr << "  Validates device-handoff path against host-copy fallback.\n";
    cerr << "  Exit 0 = every executed case passed; 1 = a case failed; 2 = incomplete (usage error or nothing executed).\n";
}

int main(int argc, char** argv) {
    // Both paths are mandatory: a missing lossy path used to print a synthetic
    // 999 dB PASS. Every runner passes both (run_decode_matrix.py), so a
    // missing argument is a usage error -> exit 2 (incomplete).
    if (argc < 3) {
        printUsage(argv[0]);
        return 2;
    }

    const char* lossless = argv[1];
    const char* lossy = argv[2];

    // Force both handoff switches ON as default for the first run.
    // W5-4: C++ equivalent of "os.environ.setdefault(...)" — only set if not
    // already in env (setenv with overwrite=0).
    // pipelineVerbose() caches the variable at its first read, so it must be set
    // before the first decode (the lossless one) for the lossy capture to see it.
    test_env::set("DNG_PIPELINE_VERBOSE", "1");
    test_env::set_if_unset("DNG_STAGE3_STAGE4_DEVICE_HANDOFF", "1");
    test_env::set_if_unset("DNG_STAGE2_STAGE4_DEVICE_HANDOFF", "1");

    cout << "=== test_device_handoff ===\n";
    cout << "Lossless DNG: " << lossless << "\n";
    cout << "Lossy DNG:    " << lossy << "\n";

    // Threshold: ≥99dB (Gotcha #44: same Halide AOT kernel, different src
    // residency; result must be bit-identical, but we allow 1dB slack for
    // any minor env-induced path variation).
    constexpr double kPsnrThreshold = 99.0;

    // Test 1: lossless — Stage3→Stage4 device handoff
    // M3 note: requireEngagement=false here; the engagement witness is the
    // lossy sample below.
    ++test_report::executed;
    if (!testSample("Lossless / Stage3-Stage4 handoff",
                    lossless,
                    "DNG_STAGE3_STAGE4_DEVICE_HANDOFF",
                    kPsnrThreshold,
                    /*requireEngagement=*/false)) {
        ++test_report::failures;
    }

    // Test 2: lossy — Stage2→Stage4 device handoff
    // Android NDK builds without libjpeg (qDNGUseLibJPEG=0) cannot decode lossy
    // (JPEG-tiled) DNGs. That is reported as an explicit SKIP -- no number, no
    // PASS -- and counted; the parser (run_decode_matrix.py
    // _parse_device_handoff_output) records it as a skip, never as a pass.
#if defined(qDNGUseLibJPEG) && qDNGUseLibJPEG == 0
    (void)lossy;
    cout << "\n[Lossy / Stage2-Stage4 handoff] [SKIP] qDNGUseLibJPEG=0 (JPEG decode unavailable)\n";
    cout << "  [Contract] SKIP reason=libjpeg-unavailable\n";
    cout << "  PSNR(handoff ON vs OFF): SKIP reason=libjpeg-unavailable\n";
    cout.flush();
    test_report::reportSkip("DeviceHandoff", "lossy", "libjpeg-unavailable");
#else
    ++test_report::executed;
    if (!testSample("Lossy / Stage2-Stage4 handoff",
                    lossy,
                    "DNG_STAGE2_STAGE4_DEVICE_HANDOFF",
                    kPsnrThreshold,
                    /*requireEngagement=*/true)) {
        ++test_report::failures;
    }
#endif

    cout << "\n=== Summary ===\n";
    cout.flush();
    return test_report::finish("DeviceHandoff");
}
