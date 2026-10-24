// idle_funnel_support.h -- helpers shared by the idle funnel test
// (native/tests/test_idle_funnel.cpp) and its performance tool
// (native/tools/perf/idle_funnel_perf.cpp). Test instrumentation only.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "raw_ffi_api.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace idle_funnel_support {

constexpr size_t kMiB = size_t{1024} * 1024;
constexpr size_t kSmallestPageBytes = 4096;

// Untimed setup that only needs the bytes resident: one write per 4 KiB page
// (the smallest page size of every leg) dirties every page, so the funnel finds
// the same resident bytes a full memset leaves, without the memset bandwidth.
inline void touch_every_page(void *p, size_t bytes) {
  auto *b = static_cast<unsigned char *>(p);
  for (size_t o = 0; o < bytes; o += kSmallestPageBytes) b[o] = 0x5A;
}

struct FunnelCounters {
  uint64_t funnel_calls = 0, runs = 0, skipped = 0, errors = 0, page = 0,
           page_unavailable = 0, last = 0, cold_ran = 0, cold_unavailable = 0,
           cold_refused = 0;
};

inline FunnelCounters read_counters() {
  FunnelCounters c;
  const int32_t rc = ceyx_debug_idle_funnel_counters(
      &c.funnel_calls, &c.runs, &c.skipped, &c.errors, &c.page,
      &c.page_unavailable, &c.last, &c.cold_ran, &c.cold_unavailable,
      &c.cold_refused);
  if (rc != 0) std::printf("[IdleFunnel] WARNING: probe rc=%d\n", (int)rc);
  return c;
}

// Pages newly obtained from the OS, so a timed write pays first-touch faults
// (an allocator could hand back cached, already-faulted pages).
inline void *os_fresh_pages(size_t bytes) {
#if defined(_WIN32)
  return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
  void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
#endif
}

inline void os_release_pages(void *p, size_t bytes) {
#if defined(_WIN32)
  (void)bytes;
  VirtualFree(p, 0, MEM_RELEASE);
#else
  munmap(p, bytes);
#endif
}

// Spec §9.1 Windows gate collision (option 1, layer isolation): cases that
// measure the funnel without step 5 skip it through the debug-only
// CEYX_DEBUG_SKIP_COLD_HANDOFF toggle (read by the library from the OS
// environment block).
inline void set_skip_cold_handoff(bool on) {
#if defined(_WIN32)
  SetEnvironmentVariableA("CEYX_DEBUG_SKIP_COLD_HANDOFF", on ? "1" : nullptr);
#else
  if (on) setenv("CEYX_DEBUG_SKIP_COLD_HANDOFF", "1", 1);
  else unsetenv("CEYX_DEBUG_SKIP_COLD_HANDOFF");
#endif
}

}  // namespace idle_funnel_support
