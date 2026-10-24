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

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

bool decode_one(const char* path) {
  RawDevelopParams develop{};
  develop.exposure_ev = 0.0f;
  develop.tone_curve_strength = 1.0f;
  develop.output_space = kRawOutputColorSpaceSrgb;
  develop.max_output_long_edge = 0u;
  develop.auto_exposure_mode = kRawAutoExposureOff;

  uint32_t pw = 0, ph = 0;
  if (raw_pipeline_probe_output_size(path, develop.max_output_long_edge, &pw,
                                      &ph) != kRawSuccess ||
      pw == 0 || ph == 0) {
    return false;
  }
  std::vector<uint8_t> dst(static_cast<size_t>(pw) * ph * 4);
  RawPipelineResult result{};
  const RawErrorCode rc = raw_pipeline_decode_file_into(path, develop,
                                                         dst.data(),
                                                         dst.size(), result);
  return rc == kRawSuccess && result.rgba_ptr == dst.data();
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> corpus = {
      "image_samples/raw_sample.arw",
      "image_samples/raw_corpus/fuji_xt3.raf",
      "image_samples/raw_corpus/fuji_xt5.raf",
  };
  if (argc > 1) {
    corpus.clear();
    for (int i = 1; i < argc; ++i) corpus.push_back(argv[i]);
  }

  // Step 0: clean baseline.
  ceyx::raw_persistent_device_arena_release_all_lanes();

  // Step 1: warmup, every file once.
  bool warmup_ok = true;
  for (const std::string& path : corpus) {
    if (!decode_one(path.c_str())) {
      std::printf("[PersistentDeviceArena] warmup decode FAILED (%s)\n",
                  path.c_str());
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
    const std::string& path = corpus[static_cast<size_t>(n) % corpus.size()];
    if (!decode_one(path.c_str())) {
      std::printf("[PersistentDeviceArena] decode %d FAILED (%s)\n", n,
                  path.c_str());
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
