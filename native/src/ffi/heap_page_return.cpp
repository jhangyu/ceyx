#include "heap_page_return.h"

// Any C++ standard header pulls in <features.h> on glibc; __GLIBC__ is
// undefined until then and the platform test below would miss glibc Linux.
#include <cstdint>
#include <cstdlib>

#include "process_environment.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#if defined(__linux__)  // includes Android
#include <cerrno>
#include <cstdio>
#include <cstring>
#endif
#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__ANDROID__) || (defined(__linux__) && defined(__GLIBC__))
#include <malloc.h>
#endif

namespace ceyx {

HeapPageReturn return_free_heap_pages() {
#if defined(__APPLE__)
  // macOS 27 xzone malloc: this call is a no-op (malloc_zone_pressure_relief_fallback
  // returns 0) and freed blocks >= 128 KiB stay in the deferred-reclaim cache. The apps
  // start with MallocLargeCache=0 (Info.plist LSEnvironment, user ruling G4,
  // INVARIANTS.md) so free() returns those pages at once; this call still serves
  // allocators that implement relief.
  (void)malloc_zone_pressure_relief(nullptr, 0);
  return HeapPageReturn::ran;
#elif defined(__ANDROID__)
  // minSdk 29 (plugin/android/build.gradle): mallopt (API 26) and M_PURGE
  // (API 28) always exist. M_PURGE_ALL is API 34 (bionic malloc.h); an older
  // bionic rejects it (returns 0), so M_PURGE runs instead.
  if (mallopt(M_PURGE_ALL, 0) == 1) return HeapPageReturn::ran;
  return mallopt(M_PURGE, 0) == 1 ? HeapPageReturn::ran : HeapPageReturn::unavailable;
#elif defined(__linux__) && defined(__GLIBC__)
  (void)malloc_trim(0);
  return HeapPageReturn::ran;
#elif defined(_WIN32)
  // The former heap-compaction call is a documented production no-op (MS Learn);
  // HeapOptimizeResources with a NULL heap decommits free
  // memory of every LFH heap in the process (MS Learn, Windows 8.1+).
  HEAP_OPTIMIZE_RESOURCES_INFORMATION info{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
  return HeapSetInformation(nullptr, HeapOptimizeResources, &info, sizeof info)
             ? HeapPageReturn::ran
             : HeapPageReturn::unavailable;
#else
#error "heap_page_return needs an adapter for this platform"
#endif
}

ColdHandoff handoff_cold_pages() {
#if defined(_WIN32)
  // The exact v1.0.9-v1.0.17 call (577191b^:lib/services/platform/working_set_trim_io.dart):
  // "removes as many pages as possible from the working set" (MS Learn).
  return SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                                  static_cast<SIZE_T>(-1))
             ? ColdHandoff::ran
             : ColdHandoff::refused;
#elif defined(__linux__)
  // MADV_PAGEOUT (kernel >= 5.4); needs swap/zram or the pages stay resident
  // (precondition for page-out). Selection = AOSP CachedAppOptimizer rule: private,
  // writable, non-exec, anonymous (inode 0). No name filter: Android names heap
  // VMAs [anon:...].
  constexpr int kMadvPageout = 21;
  std::FILE *maps = std::fopen("/proc/self/maps", "r");
  if (maps == nullptr) return ColdHandoff::refused;
  int ok = 0, einval = 0, other = 0;
  char line[512];
  while (std::fgets(line, sizeof line, maps) != nullptr) {
    unsigned long lo = 0, hi = 0, inode = 0;
    char perms[8] = {};
    int path_at = 0;
    if (std::sscanf(line, "%lx-%lx %7s %*s %*s %lu %n", &lo, &hi, perms, &inode, &path_at) < 4) continue;
    if (perms[0] != 'r' || perms[1] != 'w' || perms[2] == 'x' || perms[3] != 'p') continue;
    if (inode != 0) continue;  // file-backed
    if (madvise(reinterpret_cast<void *>(lo), hi - lo, kMadvPageout) == 0) ++ok;
    else if (errno == EINVAL) ++einval;
    else ++other;  // e.g. ENOMEM: range vanished between read and call
  }
  std::fclose(maps);
  if (ok > 0) return ColdHandoff::ran;
  return (einval > 0 && other == 0) ? ColdHandoff::unavailable : ColdHandoff::refused;
#elif defined(__APPLE__)
  // APPROVED technically-unreachable exception: MADV_PAGEOUT is
  // "internal only" (ENOTSUP), VM_BEHAVIOR_PAGEOUT "development only".
  return ColdHandoff::unavailable;
#else
#error "heap_page_return needs an adapter for this platform"
#endif
}

bool cold_handoff_skipped_for_debug() {
  const std::optional<std::string> value =
      process_environment_variable("CEYX_DEBUG_SKIP_COLD_HANDOFF");
  return value.has_value() && *value == "1";
}

}  // namespace ceyx
