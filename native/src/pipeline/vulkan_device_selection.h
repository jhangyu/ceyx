// vulkan_device_selection.h — Vulkan device selection and its device-memory
// reading (vulkan_device_selection.cpp). Vulkan legs only.
#pragma once

#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
#include <cstdint>

namespace ceyx {

// Selects the Vulkan device once per process and publishes the GPU capability
// record. False = no usable Vulkan device; a failed selection is not retried.
bool select_vulkan_device_once();

// Live VK_EXT_memory_budget reading of the device the Halide runtime opened:
// heapUsage summed over the device-local heaps. False when the runtime has no
// context yet (never creates one) or the device cannot report a budget.
bool query_vulkan_device_local_memory(uint64_t *usage_sum);

}  // namespace ceyx
#endif
