// gpu_host_memory.cpp — see gpu_host_memory.h for the contract.
//
// Layout: one registry and one bind path shared by every backend; one
// device_allocate / device_free adapter per GPU API (Metal, Vulkan) with the
// same observable behaviour; one plain host-memory arm used when no device can
// back the allocation.
#include "gpu_host_memory.h"

#include <cstdlib>
#include <iterator>
#include <map>
#include <mutex>
#include <type_traits>

#include "dng_halide_device.h"
#include "gpu_capability.h"
#include "raw_persistent_device_arena.h"  // kRawDeviceArenaAlignmentBytes

#if defined(CEYX_HALIDE_VULKAN_BACKEND)
// Types only: every Vulkan entry point is resolved through the loader the
// Halide runtime itself uses, as dng_halide_device.cpp does.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "HalideRuntimeVulkan.h"
// Not declared in any public Halide v21 header; extern "C" WEAK definitions in
// the Vulkan runtime fork linked on every Vulkan build.
extern "C" void *halide_vulkan_get_symbol(void *user_context, const char *name);
extern "C" bool halide_vulkan_is_initialized();
#elif defined(__APPLE__)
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

uintptr_t align_up(uintptr_t address) {
  return (address + kAlignmentBytes - 1) / kAlignmentBytes * kAlignmentBytes;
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
  uint64_t device = 0;  // VkDevice that owns the Vulkan objects | 0
};

#if defined(CEYX_HALIDE_VULKAN_BACKEND)

struct VulkanFunctions {
  PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties = nullptr;
  PFN_vkCreateBuffer create_buffer = nullptr;
  PFN_vkDestroyBuffer destroy_buffer = nullptr;
  PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = nullptr;
  PFN_vkAllocateMemory allocate_memory = nullptr;
  PFN_vkFreeMemory free_memory = nullptr;
  PFN_vkMapMemory map_memory = nullptr;
  PFN_vkUnmapMemory unmap_memory = nullptr;
  PFN_vkBindBufferMemory bind_buffer_memory = nullptr;
};

// Resolved once against the Halide runtime's instance (one device per process).
const VulkanFunctions *vulkan_functions(VkInstance instance) {
  static const VulkanFunctions *functions = [instance]() -> const VulkanFunctions * {
    auto get_instance_proc_address = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        halide_vulkan_get_symbol(nullptr, "vkGetInstanceProcAddr"));
    if (get_instance_proc_address == nullptr) return nullptr;
    auto *loaded = new VulkanFunctions();  // leaked: used until process exit
    auto load = [&](auto &slot, const char *name) {
      slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(
          get_instance_proc_address(instance, name));
      return slot != nullptr;
    };
    const bool complete =
        load(loaded->get_memory_properties, "vkGetPhysicalDeviceMemoryProperties") &&
        load(loaded->create_buffer, "vkCreateBuffer") &&
        load(loaded->destroy_buffer, "vkDestroyBuffer") &&
        load(loaded->get_buffer_memory_requirements, "vkGetBufferMemoryRequirements") &&
        load(loaded->allocate_memory, "vkAllocateMemory") &&
        load(loaded->free_memory, "vkFreeMemory") &&
        load(loaded->map_memory, "vkMapMemory") &&
        load(loaded->unmap_memory, "vkUnmapMemory") &&
        load(loaded->bind_buffer_memory, "vkBindBufferMemory");
    return complete ? loaded : nullptr;
  }();
  return functions;
}

// HOST_VISIBLE | HOST_COHERENT is required. Preferred: HOST_CACHED (the CPU
// reads every slot), then DEVICE_LOCAL matching the effective memory model
// (unified: the GPU's own memory; discrete: system memory reached by DMA).
int pick_memory_type(const VkPhysicalDeviceMemoryProperties &memory, uint32_t type_bits,
                     bool unified_memory) {
  constexpr VkMemoryPropertyFlags kRequired =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  int best = -1;
  int best_score = -1;
  for (uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
    const VkMemoryPropertyFlags flags = memory.memoryTypes[index].propertyFlags;
    if ((type_bits & (1u << index)) == 0 || (flags & kRequired) != kRequired) continue;
    const bool device_local = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    const int score = ((flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0 ? 2 : 0) +
                      (device_local == unified_memory ? 1 : 0);
    if (score > best_score) {
      best = static_cast<int>(index);
      best_score = score;
    }
  }
  return best;
}

bool device_allocate(size_t bytes, bool unified_memory, DeviceAllocation *out) {
  halide_vulkan_memory_allocator *allocator = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  if (halide_vulkan_acquire_context(nullptr, &allocator, &instance, &device, &physical_device,
                                    &queue, &queue_family, &messenger, true) != 0) {
    return false;
  }
  halide_vulkan_release_context(nullptr, instance, device, queue, messenger);
  const VulkanFunctions *vk = vulkan_functions(instance);
  if (vk == nullptr) return false;

  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size = bytes;
  buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                      VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkBuffer buffer = VK_NULL_HANDLE;
  if (vk->create_buffer(device, &buffer_info, nullptr, &buffer) != VK_SUCCESS) return false;

  VkMemoryRequirements requirements{};
  vk->get_buffer_memory_requirements(device, buffer, &requirements);
  VkPhysicalDeviceMemoryProperties memory_properties{};
  vk->get_memory_properties(physical_device, &memory_properties);
  const int memory_type =
      pick_memory_type(memory_properties, requirements.memoryTypeBits, unified_memory);
  if (memory_type < 0) {
    vk->destroy_buffer(device, buffer, nullptr);
    return false;
  }

  // One extra alignment unit: the mapping is only guaranteed
  // minMemoryMapAlignment-aligned, and the slot must start on a 16384 boundary.
  VkMemoryAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocate_info.allocationSize = requirements.size + kAlignmentBytes;
  allocate_info.memoryTypeIndex = static_cast<uint32_t>(memory_type);
  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (vk->allocate_memory(device, &allocate_info, nullptr, &memory) != VK_SUCCESS) {
    vk->destroy_buffer(device, buffer, nullptr);
    return false;
  }
  void *mapped = nullptr;
  bool bound = vk->map_memory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS;
  const uintptr_t host = bound ? align_up(reinterpret_cast<uintptr_t>(mapped)) : 0;
  const VkDeviceSize offset = bound ? host - reinterpret_cast<uintptr_t>(mapped) : 0;
  bound = bound && requirements.alignment != 0 && offset % requirements.alignment == 0 &&
          vk->bind_buffer_memory(device, buffer, memory, offset) == VK_SUCCESS;
  if (!bound) {
    if (mapped != nullptr) vk->unmap_memory(device, memory);
    vk->destroy_buffer(device, buffer, nullptr);
    vk->free_memory(device, memory, nullptr);
    return false;
  }
  out->allocation.host = reinterpret_cast<void *>(host);
  out->allocation.bytes = bytes;
  out->allocation.device_buffer = (uint64_t)buffer;
  out->allocation.device_memory = (uint64_t)memory;
  out->device = (uint64_t)device;
  return true;
}

void device_free(const DeviceAllocation &entry) {
  // An entry exists only after device_allocate resolved the functions, so the
  // null instance below never reaches the one-time load.
  // After halide_device_release (process exit) the VkDevice and everything it
  // owned are gone; there is nothing left to destroy.
  if (!halide_vulkan_is_initialized()) return;
  const VulkanFunctions *vk = vulkan_functions(VK_NULL_HANDLE);
  if (vk == nullptr) return;
  const VkDevice device = (VkDevice)entry.device;
  const VkDeviceMemory memory = (VkDeviceMemory)entry.allocation.device_memory;
  vk->destroy_buffer(device, (VkBuffer)entry.allocation.device_buffer, nullptr);
  vk->unmap_memory(device, memory);
  vk->free_memory(device, memory, nullptr);
}

#elif defined(__APPLE__)

using ObjectiveCSendNewBufferNoCopy = void *(*)(void *, SEL, void *, unsigned long,
                                                unsigned long, void *);
using ObjectiveCSendVoidNoArgument = void (*)(void *, SEL);
// MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache == 0.
constexpr unsigned long kMetalResourceStorageModeSharedOptions = 0;

bool device_allocate(size_t bytes, bool unified_memory, DeviceAllocation *out) {
  (void)unified_memory;  // shared storage is GPU-visible on every Metal device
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

}  // namespace

bool gpu_host_memory_allocate(size_t bytes, GpuHostAllocation *out) {
  if (out == nullptr || bytes == 0) return false;
  const size_t rounded = round_up_to_alignment(bytes);
  if (rounded < bytes) return false;  // overflow
  const GpuCapabilityRecord record = gpu_capability_record();
  if (record.device_selected && record.can_allocate_gpu_visible_host_memory) {
    DeviceAllocation entry;
    if (device_allocate(rounded, record.unified_memory, &entry)) {
      std::lock_guard<std::mutex> guard(registry_lock());
      registry()[reinterpret_cast<uintptr_t>(entry.allocation.host)] = entry;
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

bool gpu_host_memory_find(const void *address, size_t bytes, GpuHostAllocation *out,
                          size_t *offset_out) {
  if (address == nullptr) return false;
  const uintptr_t start = reinterpret_cast<uintptr_t>(address);
  std::lock_guard<std::mutex> guard(registry_lock());
  auto after = registry().upper_bound(start);
  if (after == registry().begin()) return false;
  const DeviceAllocation &entry = std::prev(after)->second;
  const size_t offset = start - reinterpret_cast<uintptr_t>(entry.allocation.host);
  if (offset >= entry.allocation.bytes || bytes > entry.allocation.bytes - offset) return false;
  if (out != nullptr) *out = entry.allocation;
  if (offset_out != nullptr) *offset_out = offset;
  return true;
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
  (void)halide_device_detach_native(nullptr, buffer);
}

}  // namespace ceyx
