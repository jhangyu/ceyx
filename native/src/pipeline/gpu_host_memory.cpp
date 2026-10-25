// gpu_host_memory.cpp — see gpu_host_memory.h for the contract.
//
// Layout: one registry and one bind path shared by every backend; one
// device_allocate / device_free adapter per GPU API (Metal, Vulkan) with the
// same observable behaviour; one plain host-memory arm used when no device can
// back the allocation.
#include "gpu_host_memory.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <mutex>

#include "dng_halide_device.h"
#include "gpu_capability.h"
#include "raw_persistent_device_arena.h"  // kRawDeviceArenaAlignmentBytes

#if defined(__APPLE__) && !defined(CEYX_HALIDE_VULKAN_BACKEND)
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/mman.h>

#include "dng_metal_context.h"
#endif

#if defined(_WIN32)
#include <malloc.h>  // _aligned_malloc / _aligned_free
#endif

namespace ceyx {
namespace {

// The pool slot alignment is the arena's (one physical constant).
constexpr size_t kAlignmentBytes = kRawDeviceArenaAlignmentBytes;

size_t round_up_to_alignment(size_t bytes) {
  return (bytes + kAlignmentBytes - 1) / kAlignmentBytes * kAlignmentBytes;
}

void *plain_allocate(size_t bytes) {
#if defined(_WIN32)
  return _aligned_malloc(bytes, kAlignmentBytes);
#else
  void *host = nullptr;
  return posix_memalign(&host, kAlignmentBytes, bytes) == 0 ? host : nullptr;
#endif
}

void plain_free(void *host) {
#if defined(_WIN32)
  _aligned_free(host);
#else
  free(host);
#endif
}

struct DeviceAllocation {
  GpuHostAllocation allocation{};
  GpuDeviceAllocation device{};  // the adapter's allocation (host cache handoffs)
  uint64_t zero_gap_layout = 0;  // gpu_host_memory_set_zero_gap_layout; 0 = none
};

#if defined(CEYX_HALIDE_VULKAN_BACKEND)

// The arena's allocation helper: HOST_VISIBLE mapped memory, HOST_CACHED
// preferred, bound at the 16384-aligned host address.
bool device_allocate(size_t bytes, DeviceAllocation *out) {
  GpuDeviceAllocation device_allocation;
  if (!gpu_device_allocation_create(bytes, true, &device_allocation, kAlignmentBytes)) {
    return false;
  }
  out->allocation.host = device_allocation.host;
  out->allocation.bytes = bytes;
  out->allocation.device_buffer = device_allocation.buffer;
  out->allocation.device_memory = device_allocation.memory;
  out->device = device_allocation;
  return true;
}

void device_free(const DeviceAllocation &entry) {
  GpuDeviceAllocation device_allocation = entry.device;
  gpu_device_allocation_release(&device_allocation);
}

#elif defined(__APPLE__)

using ObjectiveCSendNewBufferNoCopy = void *(*)(void *, SEL, void *, unsigned long,
                                                unsigned long, void *);
using ObjectiveCSendVoidNoArgument = void (*)(void *, SEL);
// MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache == 0.
constexpr unsigned long kMetalResourceStorageModeSharedOptions = 0;

uintptr_t align_up(uintptr_t address) {
  return (address + kAlignmentBytes - 1) / kAlignmentBytes * kAlignmentBytes;
}

bool device_allocate(size_t bytes, DeviceAllocation *out) {
  void *device = metal_shared_device_handle_ensure_created();
  if (device == nullptr) return false;
  // newBufferWithBytesNoCopy needs page-aligned mmap/vm_allocate memory. Map
  // one extra alignment unit and trim, so the start is 16384-aligned on hosts
  // with 4 KiB pages too.
  const size_t mapped_bytes = bytes + kAlignmentBytes;
  void *mapped = mmap(nullptr, mapped_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (mapped == MAP_FAILED) return false;
  const uintptr_t base = reinterpret_cast<uintptr_t>(mapped);
  const uintptr_t host = align_up(base);
  if (host > base) munmap(mapped, host - base);
  const size_t tail = mapped_bytes - (host - base) - bytes;
  if (tail > 0) munmap(reinterpret_cast<void *>(host + bytes), tail);
  // NULL deallocator: the pages are unmapped by device_free, never by Metal.
  void *buffer = reinterpret_cast<ObjectiveCSendNewBufferNoCopy>(objc_msgSend)(
      device, sel_registerName("newBufferWithBytesNoCopy:length:options:deallocator:"),
      reinterpret_cast<void *>(host), static_cast<unsigned long>(bytes),
      kMetalResourceStorageModeSharedOptions, nullptr);
  if (buffer == nullptr) {
    munmap(reinterpret_cast<void *>(host), bytes);
    return false;
  }
  out->allocation.host = reinterpret_cast<void *>(host);
  out->allocation.bytes = bytes;
  out->allocation.device_buffer = reinterpret_cast<uint64_t>(buffer);
  out->allocation.device_memory = 0;
  // `device` stays empty: ordinary process pages wrapped as shared storage are
  // CPU cached and coherent with the GPU, so the host cache handoffs are
  // no-ops (gpu_device_allocation_flush_host_writes on Metal).
  return true;
}

void device_free(const DeviceAllocation &entry) {
  reinterpret_cast<ObjectiveCSendVoidNoArgument>(objc_msgSend)(
      reinterpret_cast<void *>(entry.allocation.device_buffer), sel_registerName("release"));
  munmap(entry.allocation.host, entry.allocation.bytes);
}

#else
#error "gpu_host_memory needs a GPU API adapter for this backend"
#endif

// Leaked like every lock on the device path (teardown order): a pool slot can
// be freed by a finalizer during process exit.
std::mutex &registry_lock() {
  static auto *lock = new std::mutex();
  return *lock;
}

// Device-backed allocations only, keyed by host address. Plain allocations are
// not registered.
std::map<uintptr_t, DeviceAllocation> &registry() {
  static auto *map = new std::map<uintptr_t, DeviceAllocation>();
  return *map;
}

// Set (never cleared) once the first device-backed allocation is registered.
// gpu_host_memory_overlaps_gpu_slot reads it so a process with no slot yet
// does not build the registry singletons: the CPU converter that calls it is
// allocation-free (test_yuv420_to_rgba C1-alloc). A slot address reaches a
// caller only after its registration, so a false read means no slot exists.
std::atomic<bool> &registry_populated() {
  static std::atomic<bool> populated{false};
  return populated;
}

}  // namespace

bool gpu_host_memory_allocate(size_t bytes, GpuHostAllocation *out) {
  if (out == nullptr || bytes == 0) return false;
  const size_t rounded = round_up_to_alignment(bytes);
  if (rounded < bytes) return false;  // overflow
  const GpuCapabilityRecord record = gpu_capability_record();
  if (record.device_selected && record.can_allocate_gpu_visible_host_memory) {
    DeviceAllocation entry;
    if (device_allocate(rounded, &entry)) {
      std::lock_guard<std::mutex> guard(registry_lock());
      registry()[reinterpret_cast<uintptr_t>(entry.allocation.host)] = entry;
      registry_populated().store(true, std::memory_order_release);
      *out = entry.allocation;
      return true;
    }
  }
  void *host = plain_allocate(rounded);
  if (host == nullptr) return false;
  *out = GpuHostAllocation{host, rounded, 0, 0};
  return true;
}

void gpu_host_memory_free(void *host) {
  if (host == nullptr) return;
  DeviceAllocation entry;
  bool device_backed = false;
  {
    std::lock_guard<std::mutex> guard(registry_lock());
    auto found = registry().find(reinterpret_cast<uintptr_t>(host));
    if (found != registry().end()) {
      entry = found->second;
      registry().erase(found);
      device_backed = true;
    }
  }
  if (device_backed) {
    device_free(entry);
  } else {
    plain_free(host);
  }
}

namespace {

// The registered allocation holding [address, address+bytes), and the offset
// of `address` in it.
bool find_entry(const void *address, size_t bytes, DeviceAllocation *out, size_t *offset_out) {
  if (address == nullptr) return false;
  const uintptr_t start = reinterpret_cast<uintptr_t>(address);
  std::lock_guard<std::mutex> guard(registry_lock());
  auto after = registry().upper_bound(start);
  if (after == registry().begin()) return false;
  const DeviceAllocation &entry = std::prev(after)->second;
  const size_t offset = start - reinterpret_cast<uintptr_t>(entry.allocation.host);
  if (offset >= entry.allocation.bytes || bytes > entry.allocation.bytes - offset) return false;
  *out = entry;
  *offset_out = offset;
  return true;
}

// The adapter allocation narrowed to [address, address+bytes). false for
// memory with no device buffer: plain host memory, which no GPU touches.
bool find_device_range(const void *address, size_t bytes, GpuDeviceAllocation *out) {
  DeviceAllocation entry;
  size_t offset = 0;
  if (!find_entry(address, bytes, &entry, &offset)) return false;
  *out = entry.device;
  out->host = const_cast<void *>(address);
  out->byte_count = entry.allocation.bytes - offset;
  out->memory_offset += offset;
  return true;
}

}  // namespace

bool gpu_host_memory_find(const void *address, size_t bytes, GpuHostAllocation *out,
                          size_t *offset_out) {
  DeviceAllocation entry;
  size_t offset = 0;
  if (!find_entry(address, bytes, &entry, &offset)) return false;
  if (out != nullptr) *out = entry.allocation;
  if (offset_out != nullptr) *offset_out = offset;
  return true;
}

bool gpu_host_memory_overlaps_gpu_slot(const void *address, size_t bytes) {
  if (address == nullptr || bytes == 0) return false;
  const uintptr_t start = reinterpret_cast<uintptr_t>(address);
  const uintptr_t end = start + bytes;
  if (end < start) return true;  // wraps the address space: refuse
  if (!registry_populated().load(std::memory_order_acquire)) return false;
  std::lock_guard<std::mutex> guard(registry_lock());
  // The last allocation starting before `end`; allocations do not overlap, so
  // it is the only one that can intersect [start, end).
  auto after = registry().lower_bound(end);
  if (after == registry().begin()) return false;
  const DeviceAllocation &entry = std::prev(after)->second;
  const uintptr_t entry_start = reinterpret_cast<uintptr_t>(entry.allocation.host);
  return entry_start + entry.allocation.bytes > start;
}

uint64_t gpu_host_memory_zero_gap_layout(const void *host) {
  std::lock_guard<std::mutex> guard(registry_lock());
  auto found = registry().find(reinterpret_cast<uintptr_t>(host));
  return found == registry().end() ? 0 : found->second.zero_gap_layout;
}

void gpu_host_memory_set_zero_gap_layout(const void *host, uint64_t layout) {
  std::lock_guard<std::mutex> guard(registry_lock());
  auto found = registry().find(reinterpret_cast<uintptr_t>(host));
  if (found != registry().end()) found->second.zero_gap_layout = layout;
}

int gpu_host_memory_flush_host_writes(const void *address, size_t bytes) {
  GpuDeviceAllocation range;
  if (!find_device_range(address, bytes, &range)) return 0;
  return gpu_device_allocation_flush_host_writes(range, bytes);
}

int gpu_host_memory_invalidate_host_cache(const void *address, size_t bytes) {
  GpuDeviceAllocation range;
  if (!find_device_range(address, bytes, &range)) return 0;
  return gpu_device_allocation_invalidate_host_cache(range, bytes);
}

int gpu_host_memory_bind_halide_buffer(halide_buffer_t *buffer, const void *address) {
  if (buffer == nullptr || buffer->device != 0 || buffer->host != address) return -1;
  GpuHostAllocation allocation{};
  size_t offset = 0;
  if (!gpu_host_memory_find(address, buffer->size_in_bytes(), &allocation, &offset) ||
      offset != 0) {
    return -1;
  }
  const halide_device_interface_t *device_interface = dng_halide_gpu_device_interface();
  if (device_interface == nullptr) return -1;
  return halide_device_wrap_native(nullptr, buffer, allocation.device_buffer, device_interface);
}

void gpu_host_memory_unbind_halide_buffer(halide_buffer_t *buffer) {
  if (buffer == nullptr || buffer->device == 0) return;
  const int rc = halide_device_detach_native(nullptr, buffer);
  if (rc != 0) {
    fprintf(stderr, "[gpu_host_memory] detach of the wrapped slot failed rc=%d (expected 0)\n", rc);
  }
}

}  // namespace ceyx
