// test_idle_funnel.cpp -- memory-reclamation campaign M1 (PARITY.md clause 4).
//
// Proves the idle funnel runs every step and moves the SAME counters on every
// leg. F1 needs no GPU and no file. F2-F4 need one decodable RAW (argv[1]).
// Default-on, local only: run by `ci.py prepush` (test-bare-binaries) before
// every push. Remote CI is compile-only (2026-09-07 decree; user ruling
// 2026-10-03).
//
// The process ends with ceyx_native_release_gpu (raw_ffi_api.h): without it
// Halide releases the GPU from this library's unload at exit, which faults in
// the Intel Vulkan driver on Windows (0xC0000409).
//
// Decodes go through the exported FFI entry (ceyx_decode_into_buffer), not the
// internal raw_pipeline_* functions: a Windows DLL exports only CEYX_FFI_EXPORT
// symbols, so the test links the same way on every leg.
//
// The funnel performance gates (slot refault cost, funnel call duration) are
// not in the suite: native/tools/perf/idle_funnel_perf.cpp (user ruling R15
// 2026-10-24, TEST_SUITE_90S_CONTRACT.md).
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "ceyx_decode_into.h"
#include "dng_ffi_api.h"
#include "heap_page_return.h"
#include "idle_funnel_support.h"
#include "raw_ffi_api.h"
#include "test_memory_instrument.h"
#include "test_report.h"

namespace {

using idle_funnel_support::FunnelCounters;
using idle_funnel_support::kMiB;
using idle_funnel_support::os_fresh_pages;
using idle_funnel_support::os_release_pages;
using idle_funnel_support::read_counters;
using idle_funnel_support::set_skip_cold_handoff;
using idle_funnel_support::touch_every_page;

constexpr const char kReportPrefix[] = "IdleFunnel";

bool decode_one(const char* path) {
  int32_t w = 0, h = 0;
  if (ceyx_probe_output_size(path, 0, &w, &h) != 0 || w <= 0 || h <= 0) {
    return false;
  }
  std::vector<uint8_t> dst(static_cast<size_t>(w) * h * 4);
  DngResult* r = ceyx_decode_into_buffer(path, 0, dst.data(), dst.size());
  const bool ok = r != nullptr && r->error_code == 0 && r->rgba_data == dst.data();
  if (r != nullptr) dng_free_result(r);
  return ok;
}

void report(const char* name, bool ok, const char* detail) {
  test_report::report(kReportPrefix, name, ok, detail);
}

}  // namespace

int main(int argc, char** argv) {
  // F0: the process-end GPU release with no GPU context is a no-op and creates
  // nothing: a funnel pass right after it still finds no GPU runtime.
  ceyx_native_release_gpu();
  FunnelCounters a = read_counters();
  ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
  FunnelCounters b = read_counters();
  report("F0_release_gpu_creates_nothing_without_gpu",
         b.skipped - a.skipped == 1 && b.runs == a.runs && b.errors == a.errors, "");

  // F1: no GPU use yet -> the release step must SKIP and must not create a device.
  a = read_counters();
  const int64_t r1 = ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
  b = read_counters();
  report("F1_funnel_counts_once", b.funnel_calls - a.funnel_calls == 1, "");
  report("F1_release_skipped_without_gpu",
         b.skipped - a.skipped == 1 && b.runs == a.runs && b.errors == a.errors && r1 >= 0, "");

  // F5 / TC-1455 (memory-reclamation M4.1): the post-shrink page return is ONE
  // step inside the funnel and reports on every leg.
  {
    const FunnelCounters before = read_counters();
    (void)ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
    const FunnelCounters after = read_counters();
    const uint64_t moved = (after.page - before.page) +
                           (after.page_unavailable - before.page_unavailable);
    report("F5_page_return_once_per_funnel_call", moved == 1, "");
#if defined(__APPLE__) || defined(_WIN32) || (defined(__linux__) && defined(__GLIBC__))
    report("F5_page_return_ran_on_desktop", after.page - before.page == 1, "");
#endif
  }

  // F6 / TC-1458 (memory-reclamation M4.3): the one physical-memory source
  // answers a positive byte count on every leg that runs native tests locally.
  report("F6_physical_memory_bytes_positive", ceyx_physical_memory_bytes() > 0, "");

  // Layer A in isolation (spec §9.1): step 5 off for F7c/F7/F9 only, and the
  // toggle itself is checked — a skipped pass must move no step-5 counter.
  set_skip_cold_handoff(true);
  {
    const FunnelCounters s0 = read_counters();
    (void)ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
    const FunnelCounters s1 = read_counters();
    report("F7s_debug_toggle_skips_step5",
           s1.funnel_calls - s0.funnel_calls == 1 && s1.cold_ran == s0.cold_ran &&
               s1.cold_unavailable == s0.cold_unavailable &&
               s1.cold_refused == s0.cold_refused,
           "");
  }

  // F7c/F7/F8 (memreclaim spec §5): funnel step 4a returns the pages of idle
  // pooled slots, and only when slots are named.
  {
    constexpr size_t kSlot = 96 * kMiB;
    constexpr size_t kS = 2 * kSlot;
    void *slots[2] = {ceyx_pool_aligned_alloc(kSlot), ceyx_pool_aligned_alloc(kSlot)};
    uint64_t sizes[2] = {kSlot, kSlot};
    char d[200];
    if (slots[0] == nullptr || slots[1] == nullptr) {
      report("F7_slot_discard_returns_resident", false, "ceyx_pool_aligned_alloc returned null");
    } else {
      touch_every_page(slots[0], kSlot);
      touch_every_page(slots[1], kSlot);
      size_t r0 = process_resident_bytes();
      (void)ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
      size_t r1 = process_resident_bytes();
      std::snprintf(d, sizeof d, "r0=%zu r1=%zu", r0, r1);
      report("F7c_no_slots_no_drop", r0 < r1 + kS / 10, d);

      r0 = process_resident_bytes();
      const int64_t ret = ceyx_native_idle_shrink(0, slots, sizes, 2);
      r1 = process_resident_bytes();
      std::snprintf(d, sizeof d, "r0=%zu r1=%zu ret=%lld", r0, r1, (long long)ret);
      report("F7_slot_discard_returns_resident",
             r0 >= r1 + kS * 9 / 10 && ret >= static_cast<int64_t>(kS * 9 / 10), d);

      bool pattern_ok = true;
      for (void *s : slots) {
        auto *b = static_cast<unsigned char *>(s);
        ceyx::prepare_slot_reuse(s, kSlot);  // as the decode worker does (decode_into.cpp)
        std::memset(b, 0xA5, kSlot);
        pattern_ok = pattern_ok && b[0] == 0xA5 && b[kSlot / 2] == 0xA5 && b[kSlot - 1] == 0xA5;
      }
      const size_t r2 = process_resident_bytes();
      std::snprintf(d, sizeof d, "r1=%zu r2=%zu pattern=%d", r1, r2, (int)pattern_ok);
      report("F8_discarded_slot_reusable", pattern_ok && r2 >= r1 + kS * 8 / 10, d);
    }
    ceyx_pool_aligned_free(slots[0]);
    ceyx_pool_aligned_free(slots[1]);
  }

  // F9 (memreclaim spec §5): funnel step 4b returns whole free pages the
  // allocator still holds. Fragmented on purpose so the allocator cannot give
  // them back by itself at free() time. Shape frozen after first green per host.
  // macOS arm64 first green 2026-10-04: 128 KiB x 512, pin every 3rd (64 KiB
  // and 64 KiB-stride-32 were returned at free(); 16 KiB and smaller stayed
  // held but malloc_zone_pressure_relief returned ~nothing; stride >= 4 coalesced).
  {
#if defined(__APPLE__) || defined(_WIN32)
    constexpr size_t kBlock = 128 * 1024;
    constexpr int kCount = 512;
#else  // glibc
    constexpr size_t kBlock = 64 * 1024;
    constexpr int kCount = 1024;
#endif
    constexpr int kPinStride = 3;
    (void)ceyx_native_idle_shrink(0, nullptr, nullptr, 0);  // settle earlier frees
    const size_t base = process_resident_bytes();
    std::vector<void *> blocks(kCount, nullptr);
    for (int i = 0; i < kCount; ++i) {
      blocks[i] = std::malloc(kBlock);
      if (blocks[i] != nullptr) std::memset(blocks[i], 0x33, kBlock);
    }
    for (int i = 0; i < kCount; ++i) {
      if (i % kPinStride != 0) {
        std::free(blocks[i]);
        blocks[i] = nullptr;
      }
    }
    const size_t r0 = process_resident_bytes();
    const size_t held = r0 > base ? r0 - base : 0;
    (void)ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
    const size_t r1 = process_resident_bytes();
    char d[200];
    const bool observable = held >= 32 * kMiB;
#if defined(_WIN32) || defined(__ANDROID__)
    // RECORDED EXCEPTION (Android: user ruling 2026-10-04, basis memreclaim-android-adb-fix.txt
    // sweep: freed-retained only 3-12 MiB across 16/64 KiB shapes; allocator returns at free()).
    // Windows: (spec §9.1 round-3 follow-up ruling 2a): the NT heap
    // returns freed blocks at free() or keeps them in partly used LFH blocks
    // HeapOptimizeResources cannot release (memreclaim-t1c-win-f9-probe.txt).
    // The basis is re-proven every run: setup must NOT reach 32 MiB held. If it
    // ever does, the exception no longer holds -> FAIL and revisit the ruling.
    std::snprintf(d, sizeof d, "recorded exception: allocator self-returns at free() base=%zu r0=%zu r1=%zu",
                  base, r0, r1);
    report("F9_allocator_trim_returns_free_pages", !observable, d);
#else
    std::snprintf(d, sizeof d, "%sbase=%zu r0=%zu r1=%zu",
                  observable ? "" : "pattern not observable ", base, r0, r1);
    report("F9_allocator_trim_returns_free_pages", observable && r0 >= r1 + held / 2, d);
#endif
    for (void *b : blocks) std::free(b);
  }
  set_skip_cold_handoff(false);  // Layer B (F10/G5) measures the real step 5

  // F10 (spec §5, Layer B): step 5 hands cold LIVE pages (not given to the
  // funnel) to the OS with content preserved. Win/Linux/Android: bytes must drop
  // and the pattern must survive the re-read. macOS: honest `unavailable`.
  {
    constexpr size_t kL = 256 * kMiB;
    std::vector<unsigned char> live(kL);
    for (size_t i = 0; i < kL; ++i) live[i] = static_cast<unsigned char>((i * 2654435761u) >> 24);
    const FunnelCounters c0 = read_counters();
    const size_t r0 = process_resident_bytes();
    const auto f10_t0 = std::chrono::steady_clock::now();
    (void)ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
    const double step5_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - f10_t0).count();
    const size_t r1 = process_resident_bytes();
    const FunnelCounters c1 = read_counters();
    bool intact = true;
    for (size_t i = 0; i < kL; i += 4099) {
      intact = intact && live[i] == static_cast<unsigned char>((i * 2654435761u) >> 24);
    }
    char d[200];
#if defined(__APPLE__)
    // Approved exception: step 5 must REPORT unavailable and move nothing.
    const bool ok = c1.cold_unavailable - c0.cold_unavailable == 1 &&
                    c1.cold_ran == c0.cold_ran && r0 < r1 + kL / 10 && intact;
    std::snprintf(d, sizeof d, "macOS step5=unavailable r0=%zu r1=%zu intact=%d", r0, r1,
                  (int)intact);
#else
    // Linux/Android: swap/zram must exist or the pattern is not observable (FAIL, never SKIP).
    const bool ok = c1.cold_ran - c0.cold_ran == 1 && intact && r0 >= r1 + kL * 9 / 10;
    std::snprintf(d, sizeof d, "r0=%zu r1=%zu intact=%d ran=%llu step5_ms=%.2f", r0, r1, (int)intact,
                  (unsigned long long)(c1.cold_ran - c0.cold_ran), step5_ms);
#endif
    report("F10_cold_pages_handoff", ok, d);
  }

#if !defined(__APPLE__)
  // Step 5 re-access gate (spec §5, frozen threshold).
  {
    using Clock = std::chrono::steady_clock;
    const auto ms_since = [](Clock::time_point t0) {
      return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    };
    char d[200];
    // G5 (Win/Linux/Android; macOS step 5 is `unavailable`): 256 MiB live data,
    // step 5, read+write all pages <= 2.0x a fresh 256 MiB write; pattern intact.
    {
      constexpr size_t kL = 256 * kMiB;
      std::vector<unsigned char> live(kL);
      for (size_t i = 0; i < kL; ++i) live[i] = static_cast<unsigned char>((i * 2654435761u) >> 24);
      const FunnelCounters g5c0 = read_counters();
      const size_t g5r0 = process_resident_bytes();
      (void)ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
      const size_t g5r1 = process_resident_bytes();
      const FunnelCounters g5c1 = read_counters();
      // User ruling R2: step 5 must have lowered resident memory by >= 0.9 x 256 MiB,
      // else the re-access cost below measures nothing ("not observable" FAIL).
      const bool step5_ran = g5c1.cold_ran - g5c0.cold_ran == 1;
      const bool observable = !step5_ran || g5r0 >= g5r1 + kL * 9 / 10;
      Clock::time_point t0 = Clock::now();
      bool intact = true;
      for (size_t i = 0; i < kL; i += 4096) {
        intact = intact && live[i] == static_cast<unsigned char>((i * 2654435761u) >> 24);
      }
      std::memset(live.data(), 0xC3, kL);
      const double reaccess = ms_since(t0);
      // Baseline (spec §9.1 option 1 (c), instrument fix): the old malloc'd
      // baseline read 0.00 ms on Windows -- stores into never-escaped malloc
      // memory may legally sink past the clock read, and a heap block may be
      // pre-faulted. Fresh OS pages make the timed write a real
      // 256 MiB first-touch workload.
      auto *f = static_cast<unsigned char *>(os_fresh_pages(kL));
      t0 = Clock::now();
      if (f != nullptr) std::memset(f, 0xC3, kL);
      const double fresh = ms_since(t0);
      const bool alloc_ok = f != nullptr && f[kL / 2] == 0xC3;
      if (f != nullptr) os_release_pages(f, kL);
      std::snprintf(d, sizeof d, "%sfresh_ms=%.2f reaccess_ms=%.2f limit_ms=600 intact=%d g5r0=%zu g5r1=%zu",
                    observable ? "" : "not observable (step 5 did not drop resident >= 0.9x256MiB) ", fresh,
                    reaccess, (int)intact, g5r0, g5r1);
      // User ruling 2026-10-04 (supersedes 180 ms): absolute criterion, re-access of the 256 MiB buffer
      // <= 600 ms on every platform where step 5 runs; no ratio. fresh_ms is informational.
      constexpr double kMaxReaccessMs = 600.0;
      report("G5_cold_page_reaccess_cost",
             observable && alloc_ok && intact && reaccess <= kMaxReaccessMs, d);
    }
  }
#endif

  if (argc < 2) {
    test_report::reportSkip(kReportPrefix, "F2_F4", "no-raw-argument");
    return test_report::finish(kReportPrefix);
  }
  // F2: after a real decode the GPU runtime exists -> the release step must RUN.
  if (!decode_one(argv[1])) {
    std::printf("[IdleFunnel] decode of %s failed\n", argv[1]);
    ceyx_native_release_gpu();
    return 2;  // a skipped real decode never reads as a pass
  }
  a = read_counters();
  ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
  b = read_counters();
  report("F2_release_runs_after_gpu_use", b.runs - a.runs == 1 && b.errors == a.errors, "");
  // F3: an immediate second pass is harmless (nothing left to free).
  ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
  FunnelCounters c = read_counters();
  report("F3_second_pass_runs_without_error", c.runs - b.runs == 1 && c.errors == b.errors, "");
  // F4: decoding after a release re-grows the pool and succeeds.
  report("F4_decode_after_release_succeeds", decode_one(argv[1]), "");
  ceyx_native_release_gpu();
  return test_report::finish(kReportPrefix);
}
