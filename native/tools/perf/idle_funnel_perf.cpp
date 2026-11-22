// idle_funnel_perf.cpp -- idle funnel performance gates, outside the test
// suite (user ruling R15 2026-10-24, TEST_SUITE_90S_CONTRACT.md). The funnel's
// functional and reclaimed-bytes checks stay in native/tests/test_idle_funnel.cpp.
//
//   G4  funnel call duration: one synchronous funnel call (512 MiB live set)
//       excluding step 5, p95 of 20 under the per-platform
//       limit below; the step-5 debug toggle must hold.
//
// Build: cmake --build native/build --target idle_funnel_perf
// Run:   ./native/build/idle_funnel_perf     (exit 0 = the gate passes)
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "idle_funnel_support.h"
#include "raw_ffi_api.h"
#include "test_report.h"

namespace {

using namespace idle_funnel_support;
using Clock = std::chrono::steady_clock;

constexpr const char kReportPrefix[] = "IdleFunnelPerf";

double ms_since(Clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

// Spec §9.1 (Windows gate collision, option 1 (b)) allows "G4 measures the
// funnel excluding the cold-page handoff": SetProcessWorkingSetSize's own
// duration swings 60-115 ms run to run on Windows, so a handoff-inclusive limit
// is flaky by construction. The handoff's real cost is gated by the test's F10/G5.
void funnel_call_duration() {
  constexpr int kN = 20;
  std::vector<unsigned char> live(512 * kMiB, 0x6C);
  std::vector<double> t;
  set_skip_cold_handoff(true);
  const FunnelCounters g0 = read_counters();
  for (int i = 0; i < kN; ++i) {
    const Clock::time_point t0 = Clock::now();
    (void)ceyx_native_idle_shrink(0);
    t.push_back(ms_since(t0));
  }
  const FunnelCounters g1 = read_counters();
  set_skip_cold_handoff(false);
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
  funnel_call_duration();
  // Release the GPU before exit (see test_idle_funnel.cpp: the Intel Vulkan
  // driver on Windows faults when Halide releases it at library unload).
  ceyx_native_release_gpu();
  return test_report::finish(kReportPrefix);
}
