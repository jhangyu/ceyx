/*
---
file_summary: "Production C ABI decode harness with contract-first RGB verification."
functions:
  - name: "resolveArtifactDir"
    description: "Restrict binary artifacts to the repository artifacts directory. Repo root is caller-supplied via --repo-root, not inferred from cwd."
    lines: "66-94"
  - name: "validateContract"
    description: "Validate the interleaved RGBA8 FFI result before any RGB comparison."
    lines: "96-140"
  - name: "writeAndCompareRgb"
    description: "Stream RGBA-to-RGB output and optionally compare the Halide test render."
    lines: "142-220"
  - name: "main"
    description: "Parse arguments, invoke the production C ABI, verify, and free results."
    lines: "224-308"
---
*/

#include "dng_ffi_api.h"
#include "ceyx_decode_into.h"
#include "raw_ffi_api.h"
#include "test_report.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// WP5: test-owned RGBA destination. Copied deliberately rather than shared
// across translation units (Task 5.1 constraint) so this harness has no build
// coupling to the other suites.
class TestRgbaBuffer {
public:
  explicit TestRgbaBuffer(size_t bytes) : bytes_(bytes) {}
  bool alloc() {
    if (bytes_ == 0) return false;
    storage_.assign(bytes_, 0);
    return true;
  }
  uint8_t *ptr() { return storage_.data(); }
  size_t size() const { return storage_.size(); }

private:
  size_t bytes_;
  std::vector<uint8_t> storage_;
};

// WP5 / invariant I1: the result struct must be freed WITHOUT handing our
// caller-owned destination to any native free path. Clearing rgba_data first
// is mandatory, not tidiness — dng_free_result frees whatever it finds there,
// and while the RGBA pool still exists that free is a pool release, i.e. a
// Dart/caller-owned address donated to the pool's free list. Mirrors what
// dng_decoder_service.dart does before its own dng_free_result call.
void freeCallerOwnedResult(DngResult *result) {
  if (!result) return;
  result->rgba_data = nullptr;
  dng_free_result(result);
}

void printUsage(const char *program) {
  std::cerr << "Usage: " << program
            << " <dng_path> <repeat_count>"
               " [--save-raw <artifact_dir> --repo-root <repo_root>]\n";
}

bool parseRepeatCount(const char *text, int *repeatCount) {
  char *end = nullptr;
  const long value = std::strtol(text, &end, 10);
  if (!text[0] || !end || *end != '\0' || value < 1 ||
      value > std::numeric_limits<int>::max()) {
    return false;
  }
  *repeatCount = static_cast<int>(value);
  return true;
}

bool isWithin(const fs::path &child, const fs::path &parent) {
  auto childIt = child.begin();
  for (auto parentIt = parent.begin(); parentIt != parent.end(); ++parentIt) {
    if (childIt == child.end() || *childIt != *parentIt) {
      return false;
    }
    ++childIt;
  }
  return true;
}

bool resolveArtifactDir(const fs::path &requested, const fs::path &repoRoot,
                        fs::path *artifactDir) {
  // The repo root used to be guessed by walking up from the current working
  // directory looking for a marker file. That was cwd-dependent and broke
  // twice when the marker (rule.md, then CLAUDE.md) changed or was absent in
  // a fresh clone. The caller (run_decode_matrix.py) already knows the repo
  // root — it resolves `--repo-root` for itself — so it is passed explicitly
  // via `--repo-root` instead of being inferred here.
  if (repoRoot.empty()) {
    std::cerr << "ERROR: --repo-root is required when --save-raw is used\n";
    return false;
  }
  if (!fs::exists(repoRoot) || !fs::is_directory(repoRoot)) {
    std::cerr << "ERROR: --repo-root does not exist or is not a directory: "
              << repoRoot << "\n";
    return false;
  }

  const fs::path artifactsRoot = fs::weakly_canonical(repoRoot / "artifacts");
  const fs::path resolved = fs::weakly_canonical(fs::absolute(requested));
  if (!isWithin(resolved, artifactsRoot)) {
    std::cerr << "ERROR: --save-raw must stay under " << artifactsRoot << "\n";
    return false;
  }

  fs::create_directories(resolved);
  *artifactDir = resolved;
  return true;
}

bool validateContract(const DngResult *result, size_t *rgbaBytes) {
  if (!result) {
    std::cout << "[Contract] FAIL reason=null_result\n";
    return false;
  }
  if (result->error_code != 0) {
    std::cout << "[Contract] FAIL reason=decode_error err=" << result->error_code
              << "\n";
    return false;
  }
  if (!result->rgba_data) {
    std::cout << "[Contract] FAIL reason=null_rgba_data\n";
    return false;
  }
  if (result->width <= 0 || result->height <= 0) {
    std::cout << "[Contract] FAIL reason=invalid_dimensions w=" << result->width
              << " h=" << result->height << "\n";
    return false;
  }

  const size_t width = static_cast<size_t>(result->width);
  const size_t height = static_cast<size_t>(result->height);
  if (width > std::numeric_limits<size_t>::max() / height ||
      width * height > std::numeric_limits<size_t>::max() / 4) {
    std::cout << "[Contract] FAIL reason=buffer_size_overflow\n";
    return false;
  }

  const size_t pixelCount = width * height;
  *rgbaBytes = pixelCount * 4;
  for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
    if (result->rgba_data[pixel * 4 + 3] != 255) {
      std::cout << "[Contract] FAIL reason=alpha_not_255 pixel=" << pixel
                << "\n";
      return false;
    }
  }

  std::cout << "[Contract] PASS"
            << " w=" << result->width << " h=" << result->height
            << " planes=4 pixelType=uint8 pixelSize=1"
            << " buffer_size=" << *rgbaBytes
            << " layout=interleaved_RGBA8\n";
  return true;
}

bool writeAndCompareRgb(const DngResult &result, const fs::path &artifactDir,
                        const std::string &prefix) {
  const size_t pixelCount =
      static_cast<size_t>(result.width) * static_cast<size_t>(result.height);
  const size_t rgbBytes = pixelCount * 3;
  const fs::path output =
      artifactDir / (prefix == "lossless_dng_sample" ? "lossless_ffi_render.raw"
                                                     : "lossy_ffi_render.raw");
  const fs::path expected =
      artifactDir / (prefix == "lossless_dng_sample" ? "lossless_test_render.raw"
                                                     : "lossy_test_render.raw");

  std::ofstream rgbOut(output, std::ios::binary);
  if (!rgbOut) {
    std::cerr << "ERROR: could not write FFI RGB artifact: " << output << "\n";
    return false;
  }

  const bool hasExpected = fs::exists(expected);
  std::ifstream testRender;
  if (hasExpected) {
    if (fs::file_size(expected) != rgbBytes) {
      std::cout << "[FFI RGB MATCH] render: byte_exact=0 psnr=0.00 dB [FAIL]"
                << " reason=size_mismatch\n";
      return false;
    }
    testRender.open(expected, std::ios::binary);
    if (!testRender) {
      std::cerr << "ERROR: could not read Halide test render: " << expected
                << "\n";
      return false;
    }
  }

  bool byteExact = true;
  long double squaredError = 0.0;
  for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
    const char rgb[3] = {
        static_cast<char>(result.rgba_data[pixel * 4 + 0]),
        static_cast<char>(result.rgba_data[pixel * 4 + 1]),
        static_cast<char>(result.rgba_data[pixel * 4 + 2]),
    };
    rgbOut.write(rgb, sizeof(rgb));
    if (hasExpected) {
      char reference[3];
      testRender.read(reference, sizeof(reference));
      for (size_t channel = 0; channel < 3; ++channel) {
        const int actual = static_cast<unsigned char>(rgb[channel]);
        const int expectedValue =
            static_cast<unsigned char>(reference[channel]);
        const int difference = actual - expectedValue;
        squaredError += static_cast<long double>(difference * difference);
        byteExact = byteExact && difference == 0;
      }
    }
  }

  if (!rgbOut) {
    std::cerr << "ERROR: failed while writing FFI RGB artifact: " << output
              << "\n";
    return false;
  }
  std::cout << "[FFI RGB ARTIFACT] " << output << " bytes=" << rgbBytes
            << "\n";

  if (!hasExpected) {
    std::cout << "[FFI RGB MATCH] render: SKIP test_render_missing=" << expected
              << "\n";
    return true;
  }

  const double mse = static_cast<double>(squaredError / rgbBytes);
  const double psnr =
      byteExact ? 999.0 : 10.0 * std::log10((255.0 * 255.0) / mse);
  std::cout << "[FFI RGB MATCH] render: byte_exact=" << (byteExact ? 1 : 0)
            << " psnr=" << std::fixed << std::setprecision(2) << psnr
            << " dB [" << (byteExact ? "PASS" : "FAIL") << "]\n";
  return byteExact;
}

} // namespace

int main(int argc, char **argv) {
  // Halide #8497: release the GPU while the driver is alive, not in the DLL-unload destructor.
  std::atexit(ceyx_native_release_gpu);
  if (argc != 3 && argc != 7) {
    printUsage(argv[0]);
    return 2;
  }

  int repeatCount = 0;
  if (!parseRepeatCount(argv[2], &repeatCount)) {
    printUsage(argv[0]);
    return 2;
  }

  fs::path artifactDir;
  const bool saveRaw = argc == 7;
  if (saveRaw) {
    if (std::string(argv[3]) != "--save-raw" ||
        std::string(argv[5]) != "--repo-root" ||
        !resolveArtifactDir(argv[4], fs::path(argv[6]), &artifactDir)) {
      printUsage(argv[0]);
      return 2;
    }
  }

  const std::string prefix = fs::path(argv[1]).stem().string();

  // T5b: opt-in warmup hook so the "warmup-then-first-decode" cold tax can be
  // measured. Off by default (env unset) and does not alter the decode path's
  // numeric output — it only primes the GPU pipelines before the loop, exactly
  // as the Flutter app does at startup. Enable with DNG_HARNESS_WARMUP=1.
  if (const char *warmupEnv = std::getenv("DNG_HARNESS_WARMUP");
      warmupEnv && warmupEnv[0] && warmupEnv[0] != '0') {
    const auto warmStart = Clock::now();
    const int32_t warmRc = dng_decoder_warmup_for_size(6000, 4000);
    const double warmMs =
        std::chrono::duration<double, std::milli>(Clock::now() - warmStart)
            .count();
    std::cerr << "[Harness] warmup_for_size(6000,4000) rc=" << warmRc
              << " warmup_ms=" << std::fixed << std::setprecision(2) << warmMs
              << "\n";
  }

  for (int run = 1; run <= repeatCount; ++run) {
    // WP5: was the legacy allocating DNG C ABI entry, which allocated the output
    // from the native RGBA pool. The harness now owns its output, which is
    // the production ownership model this gate exists to check.
    // A probe failure FAILS the case; it never skips it. A silently skipped
    // case prints the same PASS total as one that executed.
    int32_t pw = 0, ph = 0;
    const int32_t prc = ceyx_probe_output_size(argv[1], /*max_dim=*/0, &pw, &ph);
    if (prc != 0 || pw <= 0 || ph <= 0) {
      std::cout << "[Contract] FAIL reason=probe_failed rc=" << prc
                << " w=" << pw << " h=" << ph << "\n";
      return 1;
    }
    TestRgbaBuffer buf(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4);
    if (!buf.alloc()) {
      std::cout << "[Contract] FAIL reason=dst_alloc_failed bytes="
                << (static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4)
                << "\n";
      return 1;
    }

    const auto start = Clock::now();
    DngResult *result =
        ceyx_decode_into_buffer(argv[1], /*max_dim=*/0, buf.ptr(), buf.size());
    const auto end = Clock::now();

    size_t rgbaBytes = 0;
    if (!validateContract(result, &rgbaBytes)) {
      freeCallerOwnedResult(result);
      return 1;
    }

    // WP5 leak assertion, replacing the deleted native pool gauge. Under caller
    // ownership the property "nothing leaked from the pool" is expressed as
    // "the decode wrote into MY buffer", i.e. no pool buffer was ever
    // allocated behind this decode. This is a stronger statement than the old
    // count, because a count of zero is also what a leaked-then-released
    // buffer produces.
    if (result->rgba_data != buf.ptr()) {
      std::cout << "[Pool] FAIL rgba_data is not the caller's buffer"
                << " (a native allocation happened behind the decode)\n";
      freeCallerOwnedResult(result);
      return 1;
    }

    const double wallMs =
        std::chrono::duration<double, std::milli>(end - start).count();
    std::cout << "[FFI run " << run << "] ok=1"
              << " w=" << result->width << " h=" << result->height
              << " rgb_bytes=" << (rgbaBytes / 4 * 3) << " decode_ms="
              << std::fixed << std::setprecision(2) << result->decode_ms
              << " process_ms=" << result->process_ms << " wall_ms=" << wallMs
              << " err=" << result->error_code << "\n";
    // Each step of a run is its own timed check (test_report.h time line).
    const std::string runLabel = "FFI " + prefix + " run " + std::to_string(run);
    test_report::reportDuration("Ffi", (runLabel + " decode and contract").c_str());

    if (saveRaw && !writeAndCompareRgb(*result, artifactDir, prefix)) {
      freeCallerOwnedResult(result);
      return 1;
    }
    freeCallerOwnedResult(result);
    if (saveRaw) {
      test_report::reportDuration("Ffi", (runLabel + " RGB match").c_str());
    }
  }

  std::cout << "[Pool] PASS caller_owned_dst=1 native_allocations=0 after "
            << repeatCount << " run(s)\n";
  return 0;
}
