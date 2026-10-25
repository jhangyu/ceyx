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
// go through gpu_host_memory_invalidate_host_cache (slots are GPU-write-only)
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

// true when any byte of [address, address+bytes) lies in a live allocation
// with a device buffer: a GPU-visible pool slot. Pool slots are GPU-write-only
// (no CPU code writes one, so the CPU cache never holds a dirty line over the
// GPU's output and no flush precedes GPU writes); every native entry that
// CPU-writes caller memory refuses such a destination through this check.
bool gpu_host_memory_overlaps_gpu_slot(const void *address, size_t bytes);

// The yuv420 layout whose alignment gaps are known to be zero in the slot that
// starts at `host` (0 = none; also for memory that is not a slot). Exact
// because slots are GPU-write-only: only a decode changes a slot's bytes, and
// the Stage4 destination records and clears this around every decode; the idle
// page discard clears it too (discarded contents are undefined on some OSes).
// The value is a caller-chosen nonzero key for the layout.
uint64_t gpu_host_memory_zero_gap_layout(const void *host);
void gpu_host_memory_set_zero_gap_layout(const void *host, uint64_t layout);

// Host cache handoffs over [address, address+bytes) of a live allocation:
// invalidate after GPU writes have retired, before the CPU reads. Flush makes
// CPU writes visible to the device; no production path calls it, because
// pool slots are GPU-write-only (gpu_host_memory_overlaps_gpu_slot). Only
// test probes that poison a slot to emulate stale memory use it. 0 on
// success, also for memory with no device buffer (no GPU touches it); else
// the backend's error code.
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
