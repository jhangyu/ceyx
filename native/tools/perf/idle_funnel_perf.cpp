// idle_funnel_perf.cpp -- idle funnel performance gates, outside the test
// suite (user ruling R15 2026-10-24, TEST_SUITE_90S_CONTRACT.md). The funnel's
// functional and reclaimed-bytes checks stay in native/tests/test_idle_funnel.cpp.
//
//   G2  slot refault cost: re-touch write of a discarded 96 MiB slot <= 1.5x
//       the write of freshly allocated OS pages (medians of 9).
//   G4  funnel call duration: one synchronous funnel call (2 slots listed,
//       512 MiB live set) excluding step 5, p95 of 20 under the per-platform
//       limit below; the step-5 debug toggle must hold.
//
// Build: cmake --build native/build --target idle_funnel_perf
// Run:   ./native/build/idle_funnel_perf     (exit 0 = both gates pass)
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "ceyx_decode_into.h"
#include "heap_page_return.h"
#include "idle_funnel_support.h"
#include "raw_ffi_api.h"
#include "test_report.h"

namespace {

using namespace idle_funnel_support;
using Clock = std::chrono::steady_clock;

constexpr const char kReportPrefix[] = "IdleFunnelPerf";
constexpr size_t kSlot = 96 * kMiB;

double ms_since(Clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

void slot_refault_cost() {
  constexpr int kN = 9;
  std::vector<double> fresh, retouch;
  for (int i = 0; i < kN; ++i) {
    void *f = os_fresh_pages(kSlot);
    if (f == nullptr) break;
    Clock::time_point t0 = Clock::now();
    std::memset(f, 0x5A, kSlot);
    fresh.push_back(ms_since(t0));
    os_release_pages(f, kSlot);

    void *slots[1] = {ceyx_pool_aligned_alloc(kSlot)};
    uint64_t sizes[1] = {kSlot};
    if (slots[0] == nullptr) break;
    touch_every_page(slots[0], kSlot);
    (void)ceyx_native_idle_shrink(0, slots, sizes, 1);
    t0 = Clock::now();
    ceyx::prepare_slot_reuse(slots[0], kSlot);  // production re-arm, timed with the write
    std::memset(slots[0], 0xA5, kSlot);
    retouch.push_back(ms_since(t0));
    ceyx_pool_aligned_free(slots[0]);
  }
  const bool ran = retouch.size() == kN;
  const double fr = ran ? median(fresh) : 0, rt = ran ? median(retouch) : 0;
  char d[200];
  std::snprintf(d, sizeof d, "fresh_ms=%.2f retouch_ms=%.2f ratio=%.2f", fr, rt,
                fr > 0 ? rt / fr : 0.0);
  test_report::report(kReportPrefix, "G2_slot_refault_cost", ran && rt <= 1.5 * fr, d);
}

// Spec §9.1 (Windows gate collision, option 1 (b)) allows "G4 measures the
// funnel excluding step 5": SetProcessWorkingSetSize's own duration swings
// 60-115 ms run to run on Windows, so a step-5-inclusive limit is flaky by
// construction. Step 5's real cost is gated by the test's F10/G5.
void funnel_call_duration() {
  constexpr int kN = 20;
  std::vector<unsigned char> live(512 * kMiB, 0x6C);
  void *slots[2] = {ceyx_pool_aligned_alloc(kSlot), ceyx_pool_aligned_alloc(kSlot)};
  uint64_t sizes[2] = {kSlot, kSlot};
  std::vector<double> t;
  set_skip_cold_handoff(true);
  const FunnelCounters g0 = read_counters();
  if (slots[0] != nullptr && slots[1] != nullptr) {
    for (int i = 0; i < kN; ++i) {
      touch_every_page(slots[0], kSlot);
      touch_every_page(slots[1], kSlot);
      const Clock::time_point t0 = Clock::now();
      (void)ceyx_native_idle_shrink(0, slots, sizes, 2);
      t.push_back(ms_since(t0));
    }
  }
  const FunnelCounters g1 = read_counters();
  set_skip_cold_handoff(false);
  ceyx_pool_aligned_free(slots[0]);
  ceyx_pool_aligned_free(slots[1]);
  std::sort(t.begin(), t.end());
  const bool ran = t.size() == kN;
  const double p95 = ran ? t[(kN * 95 + 99) / 100 - 1] : 0;
  const bool step5_skipped = g1.cold_ran == g0.cold_ran &&
                             g1.cold_unavailable == g0.cold_unavailable &&
                             g1.cold_refused == g0.cold_refused;
  // Limit per spec §9.1 "Round-3 final G4 ruling", Windows raised to 150 ms by
  // user ruling 2026-10-04 (real DiscardVirtualMemory + HeapOptimizeResources
  // cost, p95 48.68 measured), 8 ms elsewhere.
#if defined(_WIN32)
  constexpr double kLimitMs = 150.0;  // user ruling 2026-10-04, supersedes 60
#else
  constexpr double kLimitMs = 8.0;
#endif
  char d[200];
  std::snprintf(d, sizeof d, "p95_ms=%.3f max_ms=%.3f limit_ms=%.0f step5_skipped=%d live_byte=%d",
                p95, ran ? t.back() : 0.0, kLimitMs, (int)step5_skipped, (int)live[live.size() / 2]);
  test_report::report(kReportPrefix, "G4_reclaim_call_duration",
                      ran && step5_skipped && p95 <= kLimitMs, d);
}

}  // namespace

int main() {
  slot_refault_cost();
  funnel_call_duration();
  // Release the GPU before exit (see test_idle_funnel.cpp: the Intel Vulkan
  // driver on Windows faults when Halide releases it at library unload).
  ceyx_native_release_gpu();
  return test_report::finish(kReportPrefix);
}
