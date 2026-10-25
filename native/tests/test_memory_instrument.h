// test_memory_instrument.h -- per-OS reading of the memory this process
// holds: the quantity an idle release must give back. It counts GPU driver
// mappings too (pool slots are GPU-visible memory wherever a device exists).
// Test instrumentation only (outside the parity guard's scope):
//   Windows  PrivateUsage   (commit charge -- the B5 quantity)
//   Apple    phys_footprint (measured: resident_size does not move for madvise)
//   Linux    VmRSS          (/proc/self/status; a Vulkan slot mapping is
//                            RssFile on Mali, so RssAnon alone misses it)
#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <thread>
#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <cstdio>
#include <cstring>
#endif

inline size_t process_backing_bytes() {
#if defined(_WIN32)
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  if (!K32GetProcessMemoryInfo(GetCurrentProcess(),
                               reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc),
                               sizeof(pmc))) {
    return 0;
  }
  return static_cast<size_t>(pmc.PrivateUsage);
#elif defined(__APPLE__)
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO,
                reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  return static_cast<size_t>(info.phys_footprint);
#else
  FILE *f = std::fopen("/proc/self/status", "r");
  if (f == nullptr) return 0;
  char line[256];
  size_t kb = 0;
  while (std::fgets(line, sizeof line, f) != nullptr) {
    if (std::strncmp(line, "VmRSS:", 6) == 0) {
      std::sscanf(line + 6, "%zu", &kb);
      break;
    }
  }
  std::fclose(f);
  return kb * 1024;
#endif
}

// Resident pages. Windows reads WorkingSetSize (step 5 trims the working set
// while the pages stay committed, so PrivateUsage would not move); elsewhere
// the backing reading already counts resident pages.
inline size_t process_resident_bytes() {
#if defined(_WIN32)
  PROCESS_MEMORY_COUNTERS pmc{};
  if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return 0;
  return static_cast<size_t>(pmc.WorkingSetSize);
#else
  return process_backing_bytes();
#endif
}

// The one wait in the memory checks (user ruling 2026-10-25, option b): the
// macOS and Mali GPU drivers finish returning freed GPU-touched memory 1-2 s
// after the free, with no public API that makes it synchronous. Re-reads
// process_resident_bytes() at doubling intervals until the reading is at or
// below `target_bytes`, and stops at kReturnObservationCap. Every platform's
// check calls this helper; it returns at once where the release is
// synchronous. The wait line is the one run_tests.py DELAY_EXCEPTIONS entry
// for this ruling.
struct ObservedReturn {
  size_t bytes;      // the last reading
  double waited_ms;  // time from the first reading to the last
};

inline ObservedReturn observe_process_memory_return(size_t target_bytes) {
  using Clock = std::chrono::steady_clock;
  constexpr std::chrono::milliseconds kReturnObservationCap{3000};
  constexpr std::chrono::milliseconds kFirstInterval{25};
  const Clock::time_point start = Clock::now();
  Clock::duration interval = kFirstInterval;
  size_t bytes = process_resident_bytes();
  while (bytes > target_bytes && Clock::now() - start < kReturnObservationCap) {
    std::this_thread::sleep_for(std::min<Clock::duration>(interval, kReturnObservationCap - (Clock::now() - start)));
    interval *= 2;
    bytes = process_resident_bytes();
  }
  return {bytes, std::chrono::duration<double, std::milli>(Clock::now() - start).count()};
}
