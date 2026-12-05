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

}  // namespace ceyx
