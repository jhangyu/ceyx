/**
 * test_device_handoff.cpp - Stage2->4 device handoff engagement (lossy DNG)
 *
 * Decodes one lossy DNG through the production pipeline with
 * DNG_PIPELINE_VERBOSE=1 and requires exactly one "[Pipeline] Stage2 on device:"
 * line: the lossy route builds Stage 2 on the device once and hands it to
 * Stage 4. The decode builds no host Stage 2, so there is no host alternative
 * to compare with; the decode matrix checks the decoded image against the
 * Adobe SDK render (run_decode_matrix.py, FFI cases).
 *
 * Usage:
 *   ./test_device_handoff <lossy_dng>
 *
 * Exit codes: 0 engaged, 1 failed, 2 incomplete (usage error or nothing run).
 */

#include <cstdint>
#include <cstdlib>
#include <cstring>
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

struct DecodeOutput {
    vector<uint8_t> rgb;  // deep copy
    uint32_t width = 0;
    uint32_t height = 0;
    bool ok = false;
};

// ---------------------------------------------------------------------------
// Engagement assertion.
//
// Run the decode with DNG_PIPELINE_VERBOSE=1, capture stderr, and require
// exactly one "[Pipeline] Stage2 on device:" line. Exactly one, not at least
// one: two would mean Stage 2 was built twice for a single decode.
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
    // production ownership model.
    //
    // A probe failure FAILS the case; it never skips it. A silently skipped
    // case prints the same PASS total as one that executed.
    DngPipelineResult probe;
    std::shared_ptr<DngParsedHeader> parsedHeader;
    if (!dng_pipeline_probe_output_size(path, /*max_dim=*/0, probe, &parsedHeader) ||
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
                                                   result, std::move(parsedHeader));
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

// ---------------------------------------------------------------------------
// Lossy sample: engagement only (see the file header).
// ---------------------------------------------------------------------------

static bool testLossyEngagement(const char* label, const char* path) {
    cout << "\n[" << label << "] path=" << path << "\n";
    StderrCapture capture;
    const bool captureOk = capture.begin("test_device_handoff_engage.log");
    DecodeOutput decoded = runDecode(path);
    const string capturedStderr = capture.end();
    const size_t engaged = countOccurrences(capturedStderr, kStage2OnDeviceMarker);
    cout << "  [Engagement] \"" << kStage2OnDeviceMarker << "\" lines=" << engaged
         << "  (required: exactly 1)"
         << (captureOk ? "" : "  [capture-setup FAILED]") << "\n";
    if (!captureOk || engaged != 1) {
        cerr << "  [Engagement] FAIL: expected exactly one Stage2 on device "
                "line, saw " << engaged
             << (captureOk ? "" : " (stderr capture could not be set up)") << ".\n";
        return false;
    }
    if (!decoded.ok) {
        cerr << "  [FAIL] " << label << " decode failed\n";
        return false;
    }
    cout << "    dimensions: " << decoded.width << "x" << decoded.height
         << "  rgb_bytes=" << decoded.rgb.size() << "\n";
    cout << "  Engagement(Stage2 on device): PASS lines=" << engaged << "\n";
    test_report::reportDuration("DeviceHandoff", (string(label) + " decode").c_str());
    return true;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

static void printUsage(const char* prog) {
    cerr << "Usage: " << prog << " <lossy_dng>\n";
    cerr << "  Requires one Stage 2 on-device build per lossy decode.\n";
    cerr << "  Exit 0 = engaged; 1 = failed; 2 = incomplete (usage error or nothing executed).\n";
}

int main(int argc, char** argv) {
    if (argc != 2) {
        printUsage(argv[0]);
        return 2;
    }

    const char* lossy = argv[1];

    // pipelineVerbose() caches the variable at its first read, so it must be set
    // before the first decode for the capture to see the marker.
    test_env::set("DNG_PIPELINE_VERBOSE", "1");

    cout << "=== test_device_handoff ===\n";
    cout << "Lossy DNG:    " << lossy << "\n";

    // Lossy — Stage2→Stage4 device handoff
    // Android NDK builds without libjpeg (qDNGUseLibJPEG=0) cannot decode lossy
    // (JPEG-tiled) DNGs. That is reported as an explicit SKIP -- no number, no
    // PASS -- and counted; the parser (run_decode_matrix.py
    // _parse_device_handoff_output) records it as a skip, never as a pass.
#if defined(qDNGUseLibJPEG) && qDNGUseLibJPEG == 0
    (void)lossy;
    cout << "\n[Lossy / Stage2-Stage4 handoff] [SKIP] qDNGUseLibJPEG=0 (JPEG decode unavailable)\n";
    cout << "  Engagement(Stage2 on device): SKIP reason=libjpeg-unavailable\n";
    cout.flush();
    test_report::reportSkip("DeviceHandoff", "lossy", "libjpeg-unavailable");
#else
    ++test_report::executed;
    if (!testLossyEngagement("Lossy / Stage2-Stage4 handoff", lossy)) {
        ++test_report::failures;
    }
#endif

    cout << "\n=== Summary ===\n";
    cout.flush();
    return test_report::finish("DeviceHandoff");
}
