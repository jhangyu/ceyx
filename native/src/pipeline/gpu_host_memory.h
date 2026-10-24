// gpu_host_memory.h — CPU memory the GPU can read and write directly.
//
// WHY: the host pool slots a decode writes into (ceyx_pool_aligned_alloc) are
// allocated here, so the GPU can use a slot as a buffer without a host-import
// extension (Android has no VK_EXT_external_memory_host). On a unified device
// the kernel writes the slot itself (0 copies); on a discrete device the
// result reaches the slot with one DMA.
//
// ONE behaviour on every backend, chosen by the GPU capability record
// (gpu_capability.h), never by a platform guard:
//   * a GPU device is selected and can allocate GPU-visible host memory:
//     the allocation has a device buffer (device_buffer != 0);
//   * otherwise: plain 16384-aligned host memory, device_buffer == 0.
// Adapters (same observable behaviour, each binding its own API):
//   Metal  — anonymous mmap pages wrapped by newBufferWithBytesNoCopy (shared
//            storage). The pages stay ordinary process memory, so the idle
//            funnel's page discard (heap_page_return.h) still returns them.
//   Vulkan — a VkBuffer bound to HOST_VISIBLE memory (HOST_CACHED preferred),
//            mapped for the lifetime of the allocation.
// The memory is CPU cached wherever the device allows; the GPU/CPU handoffs
// go through gpu_host_memory_flush_host_writes / _invalidate_host_cache
// (HOST MEMORY MODEL, raw_persistent_device_arena.h).
//
// Thread safety: every function may be called from any thread.

#ifndef CEYX_GPU_HOST_MEMORY_H
#define CEYX_GPU_HOST_MEMORY_H

#include <cstddef>
#include <cstdint>

#include "HalideRuntime.h"

namespace ceyx {

struct GpuHostAllocation {
  void *host;               // CPU address, 16384-aligned
  size_t bytes;             // rounded to 16384
  uint64_t device_buffer;   // id<MTLBuffer> (Metal) | VkBuffer (Vulkan) | 0 = plain host memory
  uint64_t device_memory;   // VkDeviceMemory (Vulkan) | 0
};

// Rounds `bytes` up to 16384. false only when no memory could be allocated
// (bytes == 0 also returns false).
bool gpu_host_memory_allocate(size_t bytes, GpuHostAllocation *out);

// `host` must come from gpu_host_memory_allocate (any arm). nullptr is a no-op.
void gpu_host_memory_free(void *host);

// true when [address, address+bytes) lies in ONE live allocation and that
// allocation has a device buffer. `out` and `offset_out` may be nullptr.
bool gpu_host_memory_find(const void *address, size_t bytes, GpuHostAllocation *out,
                          size_t *offset_out);

// Host cache handoffs over [address, address+bytes) of a live allocation:
// flush after CPU writes, before GPU work reads or writes the range (a dirty
// CPU cache line written back later would overwrite GPU results); invalidate
// after GPU writes have retired, before the CPU reads. 0 on success, also for
// memory with no device buffer (no GPU touches it); else the backend's error
// code.
int gpu_host_memory_flush_host_writes(const void *address, size_t bytes);
int gpu_host_memory_invalidate_host_cache(const void *address, size_t bytes);

// Binds the device side of `buffer` (buffer->host == address) to the
// allocation. 0 = bound. Never frees. Refuses (non-zero) when the buffer
// already has device memory, when `address` is not the start of an allocation
// with a device buffer, or when the buffer is larger than the allocation.
// ponytail: start-of-allocation only; a sub-range bind needs a cropped device view.
int gpu_host_memory_bind_halide_buffer(halide_buffer_t *buffer, const void *address);

// Drops a binding made by gpu_host_memory_bind_halide_buffer. The memory stays
// allocated.
void gpu_host_memory_unbind_halide_buffer(halide_buffer_t *buffer);

}  // namespace ceyx

#endif  // CEYX_GPU_HOST_MEMORY_H
