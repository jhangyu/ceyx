// test_persistent_device_arena.cpp — zero per-frame device allocation gate.
//
// Drives the generic RAW route on ONE lane (this process's main thread — a
// lane is single-threaded by construction) over the 3-file in-repo corpus
// (image_samples/raw_sample.arw, image_samples/raw_corpus/fuji_xt3.raf,
// fuji_xt5.raf) and reads the five process-wide counters via
// ceyx_debug_persistent_device_arena_counters() (native/include/raw_ffi_api.h).
//
// Procedure:
//   0. raw_persistent_device_arena_release_all_lanes() — clean baseline.
//   Setup: every corpus file is unpacked once on the CPU (LibRaw, one thread
//      per file); both passes below run the GPU route on that one unpack.
//   1. Warmup = every corpus file decoded once. Regions only grow and each
//      region's size is a function of the file, so after the warmup every
//      region holds the corpus maximum, whichever route and residency arm
//      bound it. (Which regions a route binds, and whether the discrete arm
//      refuses a host-backed buffer on a device-only region, is decided by the
//      route and the arena, not by this driver.)
//   2. One measured pass: every corpus file decoded once more.
//
// Four required assertions, none may stand alone:
//   1. allocation_count after warmup = non-zero (the arena exists).
//   2. allocation_count delta across the measured pass = exactly 0.
//   3. growth_reallocation_count delta across the measured pass = 0.
//   4. binding_count delta across the measured pass >= its decode count — at least one
//      region bound per decode, so "zero allocations because it works" is
//      distinguishable from "zero allocations because the arena is absent".
// The arena log (stderr) must show no `event=binding_failure` line; the
// artifact command checks that, not this driver.
//
// Runs on either residency arm: CEYX_GPU_MEMORY_MODEL=discrete selects the
// discrete arm (gpu_capability.h).

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "libraw_frontend.h"
#include "libraw_gpu_input_adapter.h"
#include "raw_ffi_api.h"
#include "raw_gpu_pipeline.h"
#include "raw_persistent_device_arena.h"
#include "test_report.h"

namespace {

using test_report::failures;
constexpr const char kReportPrefix[] = "PersistentDeviceArena";

void report(const char* name, bool ok, const char* detail) {
  test_report::report(kReportPrefix, name, ok, detail);
}

struct ArenaCounters {
  uint64_t allocation_count = 0;
  uint64_t growth_reallocation_count = 0;
  uint64_t binding_count = 0;
  uint64_t resident_device_bytes = 0;
  uint64_t live_lane_count = 0;
};

ArenaCounters read_counters() {
  ArenaCounters c;
  const int32_t rc = ceyx_debug_persistent_device_arena_counters(
      &c.allocation_count, &c.growth_reallocation_count, &c.binding_count,
      &c.resident_device_bytes, &c.live_lane_count);
  if (rc != 0) {
    std::printf(
        "[PersistentDeviceArena] WARNING: "
        "ceyx_debug_persistent_device_arena_counters returned %d "
        "(non-zero means all out-pointers were null; this driver always "
        "passes all five, so a non-zero rc here is a probe defect)\n",
        (int)rc);
  }
  return c;
}

void print_counters(const char* label, const ArenaCounters& c) {
  std::printf(
      "[PersistentDeviceArena] %s: allocation_count=%llu "
      "growth_reallocation_count=%llu binding_count=%llu "
      "resident_device_bytes=%llu live_lane_count=%llu\n",
      label, (unsigned long long)c.allocation_count,
      (unsigned long long)c.growth_reallocation_count,
      (unsigned long long)c.binding_count,
      (unsigned long long)c.resident_device_bytes,
      (unsigned long long)c.live_lane_count);
}

// One corpus file unpacked once on the CPU. The arena is bound only by the GPU
// route (raw_pipeline_decode_to_rgba_into, the same call the file entry makes
// after its unpack), so the warmup and the measured pass both decode from this
// one unpack instead of paying the CPU unpack twice.
struct UnpackedFile {
  std::string path;
  LibRawFrontendContext context;
  LibRawGpuInputAdapter adapter;
  RawGpuInput input{};
  RawDevelopParams develop{};
  size_t output_bytes = 0;
  bool ready = false;
};

// Runs on an unpacker thread: CPU only, no arena, no GPU.
void unpack(UnpackedFile& file) {
  file.develop.auto_exposure_mode = kRawAutoExposureOff;
  char reason[256] = {0};
  if (file.context.open_and_unpack(file.path.c_str()) != kRawSuccess ||
      file.adapter.build(file.context, &file.input, &file.develop, reason,
                         sizeof(reason)) != kRawSuccess) {
    std::printf("[PersistentDeviceArena] unpack FAILED (%s) %s\n", file.path.c_str(), reason);
    return;
  }
  // The caller knobs the file entry restores after the adapter's build.
  file.develop.exposure_ev = 0.0f;
  file.develop.tone_curve_strength = 1.0f;
  file.develop.output_space = kRawOutputColorSpaceSrgb;
  file.develop.max_output_long_edge = 0u;
  file.ready = file.output_bytes != 0;
}

// Every decode writes into the one caller buffer sized for the largest corpus
// file, as a caller's pooled slot is reused: the arena is the measured object,
// so the driver does not allocate and fault a fresh output buffer per decode.
bool decode_one(const UnpackedFile& file, std::vector<uint8_t>& dst) {
  if (!file.ready) return false;
  RawPipelineResult result{};
  const RawErrorCode rc = raw_pipeline_decode_to_rgba_into(
      file.input, file.develop, dst.data(), file.output_bytes, result);
  return rc == kRawSuccess && result.rgba_ptr == dst.data();
}

}  // namespace

int main(int argc, char** argv) {
  // Halide #8497: release the GPU while the driver is alive, not in the DLL-unload destructor.
  std::atexit(ceyx_native_release_gpu);
  std::vector<std::string> corpus = {
      "image_samples/raw_sample.arw",
      "image_samples/raw_corpus/fuji_xt3.raf",
      "image_samples/raw_corpus/fuji_xt5.raf",
  };
  if (argc > 1) {
    corpus.clear();
    for (int i = 1; i < argc; ++i) corpus.push_back(argv[i]);
  }

  // Output extents come from the open-only probe, so the one output buffer is
  // sized before any unpack. The unpacks are CPU-only and touch no arena, so
  // they run one thread per file, and the warmup decodes each file on this one
  // lane (the main thread) as soon as its unpack is done.
  std::vector<std::unique_ptr<UnpackedFile>> files;
  size_t largest_output_bytes = 0;
  for (const std::string& path : corpus) {
    files.push_back(std::make_unique<UnpackedFile>());
    files.back()->path = path;
    uint32_t width = 0, height = 0;
    if (raw_pipeline_probe_output_size(path.c_str(), 0u, &width, &height) == kRawSuccess) {
      files.back()->output_bytes = static_cast<size_t>(width) * height * 4;
    }
    largest_output_bytes = std::max(largest_output_bytes, files.back()->output_bytes);
  }
  std::vector<uint8_t> dst(largest_output_bytes);
  std::vector<std::thread> unpackers;
  for (const auto& file : files) {
    unpackers.emplace_back([&file] { unpack(*file); });
  }

  // Step 0: clean baseline.
  ceyx::raw_persistent_device_arena_release_all_lanes();

  // Step 1: warmup, every file once.
  bool warmup_ok = true;
  for (size_t i = 0; i < files.size(); ++i) {
    unpackers[i].join();
    if (!decode_one(*files[i], dst)) {
      std::printf("[PersistentDeviceArena] warmup decode FAILED (%s)\n",
                  files[i]->path.c_str());
      warmup_ok = false;
    }
  }
  CHECK("warmup_decode_ok", warmup_ok,
        "every corpus file must decode for the measured window to be "
        "post-growth");
  const ArenaCounters after_warmup = read_counters();
  print_counters("after warmup", after_warmup);

  // Required condition 1.
  CHECK("condition1_allocation_count_nonzero_after_warmup",
        after_warmup.allocation_count != 0, "the arena's own creation");

  // Step 2: the measured pass, every corpus file once more.
  const int measured_decode_count = static_cast<int>(corpus.size());
  bool all_measured_ok = true;
  for (int n = 1; n <= measured_decode_count; ++n) {
    const UnpackedFile& file = *files[static_cast<size_t>(n) % files.size()];
    if (!decode_one(file, dst)) {
      std::printf("[PersistentDeviceArena] decode %d FAILED (%s)\n", n,
                  file.path.c_str());
      all_measured_ok = false;
    }
  }
  CHECK("measured_window_decodes_ok", all_measured_ok,
        "all measured-window decodes must succeed for the counters to be "
        "meaningful");

  const ArenaCounters after_measured = read_counters();
  print_counters("after measured window", after_measured);

  const int64_t allocation_delta =
      static_cast<int64_t>(after_measured.allocation_count) -
      static_cast<int64_t>(after_warmup.allocation_count);
  const int64_t growth_delta =
      static_cast<int64_t>(after_measured.growth_reallocation_count) -
      static_cast<int64_t>(after_warmup.growth_reallocation_count);
  const uint64_t binding_delta =
      after_measured.binding_count - after_warmup.binding_count;
  std::printf(
      "[PersistentDeviceArena] measured window allocation_delta=%lld "
      "growth_delta=%lld binding_delta=%llu\n",
      (long long)allocation_delta, (long long)growth_delta,
      (unsigned long long)binding_delta);

  // Required condition 2.
  CHECK("condition2_allocation_delta_is_exactly_0", allocation_delta == 0,
        "steady state, zero new device allocations across the measured "
        "window");

  // Required condition 3.
  CHECK("condition3_growth_delta_is_0", growth_delta == 0,
        "the warmup decoded every file, so every region already holds its "
        "corpus maximum");

  // Required condition 4.
  CHECK("condition4_at_least_one_binding_per_measured_decode",
        binding_delta >= static_cast<uint64_t>(measured_decode_count),
        "distinguishes 'zero allocations because it works' from 'zero "
        "allocations because the arena is absent'");

  return test_report::finish(kReportPrefix);
}
