#include "heap_page_return.h"

// Any C++ standard header pulls in <features.h> on glibc; __GLIBC__ is
// undefined until then and the platform test below would miss glibc Linux.
#include <cstdint>
#include <cstdlib>

#if defined(_WIN32)
#include <windows.h>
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

}  // namespace ceyx
