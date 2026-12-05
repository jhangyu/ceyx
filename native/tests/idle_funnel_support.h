// idle_funnel_support.h -- helpers shared by the idle funnel test
// (native/tests/test_idle_funnel.cpp) and its performance tool
// (native/tools/perf/idle_funnel_perf.cpp). Test instrumentation only.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "raw_ffi_api.h"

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
           page_unavailable = 0, last = 0;
};

inline FunnelCounters read_counters() {
  FunnelCounters c;
  const int32_t rc = ceyx_debug_idle_funnel_counters(
      &c.funnel_calls, &c.runs, &c.skipped, &c.errors, &c.page,
      &c.page_unavailable, &c.last);
  if (rc != 0) std::printf("[IdleFunnel] WARNING: probe rc=%d\n", (int)rc);
  return c;
}

}  // namespace idle_funnel_support
