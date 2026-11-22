#pragma once

#include <cstddef>

namespace ceyx {

// Funnel step 3. ONE contract on every leg; the platform
// call is an adapter detail inside heap_page_return.cpp.
//
// Ask the platform allocator to hand free heap pages back to the OS.
// `unavailable` is an OS capability limit (the allocator refused), never "this
// leg has no mechanism".
enum class HeapPageReturn { ran, unavailable };
HeapPageReturn return_free_heap_pages();

// Funnel step 4 (Layer B, OQ-1 ruling): hand cold LIVE pages to the OS, contents
// preserved (touching a page restores it). Reports the OS's own answer, never a
// constant `ran`. `unavailable` = OS capability (macOS: no app-callable API,
// user-approved exception; Linux/Android: EINVAL / kernel < 5.4); `refused` =
// the call was made and failed.
enum class ColdHandoff { ran, unavailable, refused };
ColdHandoff handoff_cold_pages();

// DEBUG/TEST-ONLY toggle: true
// while the process environment holds CEYX_DEBUG_SKIP_COLD_HANDOFF=1, so the
// Layer-A residency cases can run the funnel without the cold-page handoff emptying the
// working set. Read from the OS environment block (not a CRT copy) so a test
// executable and this library agree even with separate CRTs. Unset = false.
bool cold_handoff_skipped_for_debug();

}  // namespace ceyx
