// raw_persistent_device_arena.cpp — see native/include/raw_persistent_device_arena.h
// for the design.
//
// PLATFORM SHAPE: one implementation for every GPU backend. The only per-API
// code is the allocation adapter (gpu_device_allocation_create / _release):
// Metal newBufferWithLength:options:, Vulkan vkCreateBuffer + vkAllocateMemory.
// Both give the same observable behaviour: a device buffer of the requested
// visibility that halide_device_wrap_native can bind. Binding, copies, roles,
// lanes and counters go through the backend-neutral Halide device API.
//
// REUSE SAFETY: reusing a region for frame N+1 before frame N's GPU work
// completes would corrupt frame N. That handshake exists implicitly today
// because Stage4 blocks until the GPU command completes. ANY future change
// making Stage4 non-blocking invalidates arena reuse.

#include "raw_persistent_device_arena.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

// Lane identity needs the platform's own thread-identity call. POSIX has
// pthread_self(); Windows (clang-cl) has no <pthread.h> at all, so it uses
// GetCurrentThreadId(). See raw_persistent_device_arena_current_lane_identifier()
// below for why the two derivations are interchangeable here.
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

#if defined(CEYX_HALIDE_VULKAN_BACKEND)
// Types only: every Vulkan entry point is resolved through the loader the
// Halide runtime itself uses, as vulkan_device_selection.cpp does.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "HalideRuntimeVulkan.h"
// Not declared in the public Halide v22.1.0 header; an extern "C" WEAK
// definition in the Vulkan runtime (halide_runtime_fork/upstream/vulkan_interface.h).
extern "C" void *halide_vulkan_get_symbol(void *user_context, const char *name);
extern "C" bool halide_vulkan_is_initialized();
// The fork's host-visible memory-type rule (halide_runtime_fork/vulkan.cpp note 11).
extern "C" int halide_vulkan_host_visible_memory_type_rank(uint32_t property_flags);
#elif defined(__APPLE__)
#include <objc/message.h>
#include <objc/runtime.h>
#include "HalideRuntime.h"
#include "dng_metal_context.h"
#else
#error "raw_persistent_device_arena.cpp: no GPU backend (Metal or the Vulkan runtime fork)"
#endif

#include "HalideRuntime.h"
#include "dng_halide_device.h"
#include "dng_pipeline_config.h"
#include "gpu_capability.h"
#include "gpu_transfer_counters.h"
#include "render_parameter_upload_cache.h"

// The lane ceiling must be the slot machinery's own absolute cap, not a second
// number that can drift away from it.
static_assert(ceyx::kRawDeviceArenaMaximumLaneCount ==
                  PipelineConfig::kAbsoluteMaxDecodeSlots,
              "kRawDeviceArenaMaximumLaneCount must equal "
              "PipelineConfig::kAbsoluteMaxDecodeSlots");

namespace ceyx {
namespace {

// Process-wide counters. Read by the debug probe from an arbitrary thread, so
// they are atomic even though each lane only increments its own work.
std::atomic<uint64_t> g_allocation_count{0};
std::atomic<uint64_t> g_growth_reallocation_count{0};
std::atomic<uint64_t> g_binding_count{0};
std::atomic<uint64_t> g_resident_device_bytes{0};
std::atomic<size_t> g_live_lane_count{0};
// Decodes that ran without an arena because the lane was refused (over the lane
// budget or marked surplus), and bindings an existing arena could not give.
std::atomic<uint64_t> g_lane_denied_count{0};
std::atomic<uint64_t> g_binding_unavailable_count{0};
// Arena objects that exist: live lanes plus retired arenas.
std::atomic<uint64_t> g_arena_count{0};

// Idle-release counters. Same shape and same reason as the five above.
std::atomic<uint64_t> g_shrink_call_count{0};
std::atomic<uint64_t> g_shrink_lanes_released{0};
std::atomic<uint64_t> g_shrink_lanes_refused{0};
std::atomic<uint64_t> g_shrink_bytes_released{0};

// 0 means "never configured": the budget then falls back to the absolute
// ceiling. Relaxed, exactly like g_configured_slots (dng_pipeline.cpp): a lane
// reading a stale budget for one decode gets a correct-but-different arena
// decision, never an incorrect decode.
std::atomic<size_t> g_configured_lane_count{0};

// UNCONFIGURED DEFAULT:
// when nothing has called raw_persistent_device_arena_configure_lane_count(),
// this deliberately returns the absolute ceiling rather than some smaller
// number. That is safe because arenas are lazily allocated per ACTUALLY
// DECODING thread (raw_persistent_device_arena_for_current_lane() only
// creates one on that thread's first arena-eligible decode) — so resident
// bytes scale with real concurrency, never with this budget. The ceiling
// only bounds how many *distinct* lanes may hold an arena at once; it is not
// a pre-allocation and an unconfigured process at low concurrency pays
// nothing for the lanes it never uses.
size_t lane_count_budget() {
  const size_t configured = g_configured_lane_count.load(std::memory_order_relaxed);
  if (configured == 0 || configured > kRawDeviceArenaMaximumLaneCount) {
    return kRawDeviceArenaMaximumLaneCount;
  }
  return configured;
}

const char *region_name(RawDeviceArenaRegion region) {
  switch (region) {
    case RawDeviceArenaRegion::kSourceMosaicRegion:
      return "source_mosaic";
    case RawDeviceArenaRegion::kStageThreeInterleavedRgbRegion:
      return "stage_three_rgb";
    case RawDeviceArenaRegion::kDestinationRgba8Region:
      return "destination_rgba8";
    case RawDeviceArenaRegion::kUploadDeviceRegion:
      return "upload_device";
    case RawDeviceArenaRegion::kStageThreePingPongRegion:
      return "stage_three_ping_pong";
  }
  return "unknown";
}

// Pre-registered line format. Deliberately unconditional (no env
// var): every event it reports — allocation, growth, binding failure, release —
// is rare by construction, and the "gate forced off" style evidence depends on
// the lines being readable without opting in. Steady-state decodes emit nothing.
constexpr const char *kOpcodeChainSlotName = "opcode_chain_slot";

void log_arena_event(const char *event, RawDecodeLaneIdentifier lane_identifier,
                     const char *storage_name, size_t byte_count) {
  std::fprintf(stderr,
               "[RawPersistentDeviceArena] event=%s lane_identifier=0x%llx "
               "region=%s byte_count=%zu allocation_count=%llu "
               "growth_reallocation_count=%llu\n",
               event,
               static_cast<unsigned long long>(lane_identifier),
               storage_name, byte_count,
               static_cast<unsigned long long>(
                   g_allocation_count.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(
                   g_growth_reallocation_count.load(std::memory_order_relaxed)));
  std::fflush(stderr);
}

// Retires the lane of a thread that is exiting (defined with the lane map).
void retire_exited_lane(RawDecodeLaneIdentifier lane_identifier);

// One per thread that has asked for an arena or a render-parameter cache. Its
// destructor runs on the exiting thread, after all of that thread's decodes
// returned, so no binding of that thread is live. It takes the lane's arena
// and the thread's render-parameter cache out of their registries and frees the
// lane index for the next thread. Without this, every thread that ever decoded
// kept its device memory until device teardown, and a process that decodes on
// many short-lived threads ran out of lanes (every later thread then paid a
// Halide host-to-device copy per decode).
//
// NO GPU CALL IN THE DESTRUCTOR: on Windows a thread_local destructor in this
// library runs at thread detach, under the loader lock. A GPU driver call there
// can wait on a driver thread that itself needs the loader lock (a deadlock).
// So the destructor only moves the objects to the retired list (two short
// mutex sections, no GPU call, nothing that waits for another thread).
//
// REUSE BEFORE RELEASE: a new lane adopts a retired arena (regions still
// allocated) and a new render-parameter cache adopts a retired one, so a
// thread that replaces an exited thread pays no fresh allocation. Arenas are
// created only when none is retired, so live plus retired arenas never exceed
// the peak number of live lanes. release_retired_lane_objects() frees what is
// left in the idle shrink and at device teardown. Same on every platform.
struct ThreadExitHook {
  RawDecodeLaneIdentifier lane_identifier = 0;
  bool armed = false;
  // One log line per thread per kind, so a thread that decodes in a loop
  // reports its refusal once. The counters still count every occurrence.
  bool lane_budget_exceeded_logged = false;
  bool surplus_lane_logged = false;
  bool binding_unavailable_logged[kRawDeviceArenaRegionCount] = {};

  ~ThreadExitHook() {
    if (armed) retire_exited_lane(lane_identifier);
  }
};

thread_local ThreadExitHook t_thread_exit_hook;

size_t round_up_to_arena_alignment(size_t byte_count) {
  const size_t alignment = kRawDeviceArenaAlignmentBytes;
  const size_t remainder = byte_count % alignment;
  if (remainder == 0) return byte_count;
  return byte_count + (alignment - remainder);
}

}  // namespace

// ---------------------------------------------------------------------------
// Per-API allocation adapter. Same observable behaviour on every backend.
// ---------------------------------------------------------------------------

#if defined(CEYX_HALIDE_VULKAN_BACKEND)

namespace {

constexpr VkBufferUsageFlags kArenaBufferUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT;

struct VulkanAllocationFunctions {
  VkDevice device = VK_NULL_HANDLE;
  PFN_vkCreateBuffer create_buffer = nullptr;
  PFN_vkDestroyBuffer destroy_buffer = nullptr;
  PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = nullptr;
  PFN_vkAllocateMemory allocate_memory = nullptr;
  PFN_vkFreeMemory free_memory = nullptr;
  PFN_vkBindBufferMemory bind_buffer_memory = nullptr;
  PFN_vkMapMemory map_memory = nullptr;
  PFN_vkFlushMappedMemoryRanges flush_mapped_memory_ranges = nullptr;
  PFN_vkInvalidateMappedMemoryRanges invalidate_mapped_memory_ranges = nullptr;
  VkPhysicalDeviceMemoryProperties memory_properties{};
  VkDeviceSize non_coherent_atom_size = 1;
};

// Leaked like every lock on the device path (teardown order).
std::mutex &vulkan_functions_lock() {
  static std::mutex *lock = new std::mutex();
  return *lock;
}

template <typename Function>
bool load_device_function(PFN_vkGetDeviceProcAddr get, VkDevice device, const char *name,
                          Function *out) {
  *out = reinterpret_cast<Function>(get(device, name));
  return *out != nullptr;
}

// The function table of Halide's current VkDevice, loaded on first use and
// again if the runtime recreated its device. Copied out under the lock, so a
// caller never reads a table that another thread is rewriting.
bool vulkan_allocation_functions(VulkanAllocationFunctions *out) {
  halide_vulkan_memory_allocator *allocator = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queue_family_index = 0;
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  if (halide_vulkan_acquire_context(nullptr, &allocator, &instance, &device, &physical_device,
                                    &queue, &queue_family_index, &messenger, true) != 0) {
    return false;
  }
  halide_vulkan_release_context(nullptr, instance, device, queue, messenger);

  std::lock_guard<std::mutex> guard(vulkan_functions_lock());
  static VulkanAllocationFunctions *cached = new VulkanAllocationFunctions();
  if (cached->device != device) {
    auto get_instance = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        halide_vulkan_get_symbol(nullptr, "vkGetInstanceProcAddr"));
    if (get_instance == nullptr) return false;
    auto get_device = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        get_instance(instance, "vkGetDeviceProcAddr"));
    auto get_memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        get_instance(instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        get_instance(instance, "vkGetPhysicalDeviceProperties"));
    if (get_device == nullptr || get_memory_properties == nullptr || get_properties == nullptr) {
      return false;
    }
    VulkanAllocationFunctions loaded;
    loaded.device = device;
    const bool complete =
        load_device_function(get_device, device, "vkCreateBuffer", &loaded.create_buffer) &&
        load_device_function(get_device, device, "vkDestroyBuffer", &loaded.destroy_buffer) &&
        load_device_function(get_device, device, "vkGetBufferMemoryRequirements",
                             &loaded.get_buffer_memory_requirements) &&
        load_device_function(get_device, device, "vkAllocateMemory", &loaded.allocate_memory) &&
        load_device_function(get_device, device, "vkFreeMemory", &loaded.free_memory) &&
        load_device_function(get_device, device, "vkBindBufferMemory",
                             &loaded.bind_buffer_memory) &&
        load_device_function(get_device, device, "vkMapMemory", &loaded.map_memory) &&
        load_device_function(get_device, device, "vkFlushMappedMemoryRanges",
                             &loaded.flush_mapped_memory_ranges) &&
        load_device_function(get_device, device, "vkInvalidateMappedMemoryRanges",
                             &loaded.invalidate_mapped_memory_ranges);
    if (!complete) return false;
    get_memory_properties(physical_device, &loaded.memory_properties);
    VkPhysicalDeviceProperties device_properties{};
    get_properties(physical_device, &device_properties);
    loaded.non_coherent_atom_size = device_properties.limits.nonCoherentAtomSize;
    *cached = loaded;
  }
  *out = *cached;
  return true;
}

// Device-only: the first DEVICE_LOCAL type allowed by `type_bits` (the Halide
// runtime's device-only selection gives the same type).
// Host-visible: the type allowed by `type_bits` with the best rank under the
// one host-visible rule, halide_vulkan_host_visible_memory_type_rank
// (halide_runtime_fork/vulkan_memory.h note 7), which the runtime's staging
// uses too. A cached type that is not coherent is handled by the handoff
// calls (HOST MEMORY MODEL, raw_persistent_device_arena.h).
int32_t find_memory_type(const VkPhysicalDeviceMemoryProperties &properties,
                         uint32_t type_bits, bool host_visible) {
  int32_t best = -1;
  int best_rank = -1;
  for (uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
    const VkMemoryPropertyFlags flags = properties.memoryTypes[index].propertyFlags;
    if ((type_bits & (1u << index)) == 0) continue;
    if (!host_visible) {
      if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) return static_cast<int32_t>(index);
      continue;
    }
    const int rank = halide_vulkan_host_visible_memory_type_rank(flags);
    if (rank > best_rank) {
      best = static_cast<int32_t>(index);
      best_rank = rank;
    }
  }
  return best;
}

}  // namespace

bool gpu_device_allocation_create(size_t byte_count, bool host_visible,
                                  GpuDeviceAllocation *out, size_t host_alignment) {
  if (out == nullptr || byte_count == 0 || (host_alignment != 0 && !host_visible)) return false;
  VulkanAllocationFunctions functions;
  if (!vulkan_allocation_functions(&functions)) return false;

  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size = static_cast<VkDeviceSize>(byte_count);
  buffer_info.usage = kArenaBufferUsage;
  buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkBuffer buffer = VK_NULL_HANDLE;
  if (functions.create_buffer(functions.device, &buffer_info, nullptr, &buffer) != VK_SUCCESS) {
    return false;
  }
  VkMemoryRequirements requirements{};
  functions.get_buffer_memory_requirements(functions.device, buffer, &requirements);

  const int32_t memory_type =
      find_memory_type(functions.memory_properties, requirements.memoryTypeBits, host_visible);
  if (memory_type < 0) {
    functions.destroy_buffer(functions.device, buffer, nullptr);
    return false;
  }

  // A host alignment adds one alignment unit: the mapping is only guaranteed
  // minMemoryMapAlignment-aligned, so the buffer is bound at the offset where
  // the aligned host address falls.
  VkMemoryAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocate_info.allocationSize = requirements.size + host_alignment;
  allocate_info.memoryTypeIndex = static_cast<uint32_t>(memory_type);
  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (functions.allocate_memory(functions.device, &allocate_info, nullptr, &memory) !=
      VK_SUCCESS) {
    functions.destroy_buffer(functions.device, buffer, nullptr);
    return false;
  }
  void *mapped = nullptr;
  bool bound = !host_visible ||
               (functions.map_memory(functions.device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) ==
                    VK_SUCCESS &&
                mapped != nullptr);
  uintptr_t host = reinterpret_cast<uintptr_t>(mapped);
  if (bound && host_alignment != 0) {
    host = (host + host_alignment - 1) / host_alignment * host_alignment;
  }
  const VkDeviceSize offset = host - reinterpret_cast<uintptr_t>(mapped);
  bound = bound && (requirements.alignment == 0 || offset % requirements.alignment == 0) &&
          functions.bind_buffer_memory(functions.device, buffer, memory, offset) == VK_SUCCESS;
  if (!bound) {
    functions.destroy_buffer(functions.device, buffer, nullptr);
    functions.free_memory(functions.device, memory, nullptr);  // also unmaps
    return false;
  }

  out->buffer = reinterpret_cast<uint64_t>(buffer);
  out->memory = reinterpret_cast<uint64_t>(memory);
  out->host = reinterpret_cast<void *>(host);
  out->byte_count = byte_count;
  out->host_visible = host_visible;
  out->host_coherent =
      (functions.memory_properties.memoryTypes[memory_type].propertyFlags &
       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
  out->memory_offset = offset;
  out->memory_byte_count = allocate_info.allocationSize;
  return true;
}

namespace {

enum class HostCacheOperation { kFlushHostWrites, kInvalidateHostCache };

// The mapped range covering [host, host + byte_count), widened to
// nonCoherentAtomSize as vkFlush/InvalidateMappedMemoryRanges require (the
// widening only touches bytes of the same VkDeviceMemory: alignment padding).
int host_cache_operation(const GpuDeviceAllocation &allocation, size_t byte_count,
                         HostCacheOperation operation) {
  if (!allocation.host_visible || allocation.host_coherent || byte_count == 0) return 0;
  if (byte_count > allocation.byte_count) {
    std::fprintf(stderr,
                 "[RawPersistentDeviceArena] event=host_cache_range_refused "
                 "byte_count=%zu allocation_byte_count=%zu\n",
                 byte_count, allocation.byte_count);
    std::fflush(stderr);
    return VK_ERROR_MEMORY_MAP_FAILED;
  }
  VulkanAllocationFunctions functions;
  if (!vulkan_allocation_functions(&functions)) return VK_ERROR_INITIALIZATION_FAILED;
  const VkDeviceSize atom = functions.non_coherent_atom_size;
  const VkDeviceSize begin = allocation.memory_offset / atom * atom;
  const VkDeviceSize end = (allocation.memory_offset + byte_count + atom - 1) / atom * atom;
  VkMappedMemoryRange range{};
  range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
  range.memory = reinterpret_cast<VkDeviceMemory>(allocation.memory);
  range.offset = begin;
  range.size = end >= allocation.memory_byte_count ? VK_WHOLE_SIZE : end - begin;
  const VkResult result =
      operation == HostCacheOperation::kFlushHostWrites
          ? functions.flush_mapped_memory_ranges(functions.device, 1, &range)
          : functions.invalidate_mapped_memory_ranges(functions.device, 1, &range);
  if (result != VK_SUCCESS) {
    std::fprintf(stderr,
                 "[RawPersistentDeviceArena] event=host_cache_operation_failed "
                 "operation=%s result=%d byte_count=%zu\n",
                 operation == HostCacheOperation::kFlushHostWrites ? "flush" : "invalidate",
                 static_cast<int>(result), byte_count);
    std::fflush(stderr);
  }
  return static_cast<int>(result);
}

}  // namespace

int gpu_device_allocation_flush_host_writes(const GpuDeviceAllocation &allocation,
                                            size_t byte_count) {
  return host_cache_operation(allocation, byte_count, HostCacheOperation::kFlushHostWrites);
}

int gpu_device_allocation_invalidate_host_cache(const GpuDeviceAllocation &allocation,
                                                size_t byte_count) {
  return host_cache_operation(allocation, byte_count, HostCacheOperation::kInvalidateHostCache);
}

void gpu_device_allocation_release(GpuDeviceAllocation *allocation) {
  if (allocation == nullptr || allocation->buffer == 0) return;
  VulkanAllocationFunctions functions;
  // After halide_device_release (process exit) the VkDevice and everything it
  // owned are gone; nothing is left to destroy, and the context must not be
  // created again. Otherwise the context exists: this allocation was made on
  // it. Every Halide Vulkan entry point waits for its own GPU work, so nothing
  // queued still uses it.
  if (halide_vulkan_is_initialized() && vulkan_allocation_functions(&functions)) {
    functions.destroy_buffer(functions.device, reinterpret_cast<VkBuffer>(allocation->buffer),
                             nullptr);
    // Freeing mapped memory unmaps it implicitly (vkFreeMemory).
    functions.free_memory(functions.device,
                          reinterpret_cast<VkDeviceMemory>(allocation->memory), nullptr);
  }
  *allocation = GpuDeviceAllocation{};
}

#elif defined(__APPLE__)

namespace {

using ObjectiveCSendNoArgument = void *(*)(void *, SEL);
using ObjectiveCSendVoidNoArgument = void (*)(void *, SEL);
using ObjectiveCSendNewBuffer = void *(*)(void *, SEL, unsigned long, unsigned long);

// MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache == 0.
// MTLResourceStorageModePrivate == MTLStorageModePrivate (2) <<
// MTLResourceStorageModeShift (4) (MTLResource.h, macOS SDK 26.0).
constexpr unsigned long kMetalResourceStorageModeSharedOptions = 0;
constexpr unsigned long kMetalResourceStorageModePrivateOptions = 2ul << 4;

}  // namespace

bool gpu_device_allocation_create(size_t byte_count, bool host_visible,
                                  GpuDeviceAllocation *out, size_t host_alignment) {
  if (out == nullptr || byte_count == 0 || (host_alignment != 0 && !host_visible)) return false;
  void *device = metal_shared_device_handle_ensure_created();
  if (device == nullptr) return false;
  void *buffer = reinterpret_cast<ObjectiveCSendNewBuffer>(objc_msgSend)(
      device, sel_registerName("newBufferWithLength:options:"),
      static_cast<unsigned long>(byte_count),
      host_visible ? kMetalResourceStorageModeSharedOptions
                   : kMetalResourceStorageModePrivateOptions);
  if (buffer == nullptr) return false;
  void *host = nullptr;
  if (host_visible) {
    host = reinterpret_cast<ObjectiveCSendNoArgument>(objc_msgSend)(
        buffer, sel_registerName("contents"));
    if (host == nullptr ||
        (host_alignment != 0 && reinterpret_cast<uintptr_t>(host) % host_alignment != 0)) {
      reinterpret_cast<ObjectiveCSendVoidNoArgument>(objc_msgSend)(buffer,
                                                                   sel_registerName("release"));
      return false;
    }
  }
  out->buffer = reinterpret_cast<uint64_t>(buffer);
  out->memory = 0;
  out->host = host;
  out->byte_count = byte_count;
  out->host_visible = host_visible;
  return true;
}

void gpu_device_allocation_release(GpuDeviceAllocation *allocation) {
  if (allocation == nullptr || allocation->buffer == 0) return;
  // A committed command buffer retains every buffer it references, so this
  // drops only our reference.
  reinterpret_cast<ObjectiveCSendVoidNoArgument>(objc_msgSend)(
      reinterpret_cast<void *>(allocation->buffer), sel_registerName("release"));
  *allocation = GpuDeviceAllocation{};
}

// Shared storage is CPU cached and coherent with the GPU (the CPU and GPU see
// each other's writes once the GPU work has completed), so both handoffs are
// no-ops; host_coherent stays true on every Metal allocation.
int gpu_device_allocation_flush_host_writes(const GpuDeviceAllocation &, size_t) { return 0; }

int gpu_device_allocation_invalidate_host_cache(const GpuDeviceAllocation &, size_t) {
  return 0;
}

#endif  // allocation adapter

// ---------------------------------------------------------------------------
// Backend-neutral part.
// ---------------------------------------------------------------------------

int gpu_device_allocation_wrap(halide_buffer_t *halide_buffer,
                               const GpuDeviceAllocation &allocation) {
  const halide_device_interface_t *device_interface = dng_halide_gpu_device_interface();
  if (halide_buffer == nullptr || halide_buffer->device != 0 || allocation.buffer == 0 ||
      device_interface == nullptr) {
    return halide_error_code_device_wrap_native_failed;
  }
  // halide_device_wrap_native sets device_interface before the backend wrap
  // and does not restore it on failure; restore it here so a failed wrap
  // leaves the buffer untouched.
  const halide_device_interface_t *previous_interface = halide_buffer->device_interface;
  const int result =
      halide_device_wrap_native(nullptr, halide_buffer, allocation.buffer, device_interface);
  if (result != halide_error_code_success) {
    halide_buffer->device = 0;
    halide_buffer->device_interface = previous_interface;
  }
  return result;
}

void gpu_device_allocation_detach(halide_buffer_t *halide_buffer) {
  if (halide_buffer == nullptr) return;
  halide_device_detach_native(nullptr, halide_buffer);
}

GpuBufferRole raw_device_arena_region_role(RawDeviceArenaRegion region) {
  switch (region) {
    case RawDeviceArenaRegion::kSourceMosaicRegion:
      return GpuBufferRole::kUpload;
    case RawDeviceArenaRegion::kDestinationRgba8Region:
      return GpuBufferRole::kReadback;
    case RawDeviceArenaRegion::kStageThreeInterleavedRgbRegion:
    case RawDeviceArenaRegion::kUploadDeviceRegion:
    case RawDeviceArenaRegion::kStageThreePingPongRegion:
      break;
  }
  return GpuBufferRole::kDeviceOnly;
}

bool gpu_buffer_role_is_host_visible(GpuBufferRole role) {
  switch (role) {
    case GpuBufferRole::kUpload:
      return true;
    case GpuBufferRole::kDeviceOnly:
      return false;
    case GpuBufferRole::kReadback:
    case GpuBufferRole::kConstant:
      break;
  }
  return gpu_capability_record().unified_memory;
}

int raw_device_arena_copy(halide_buffer_t *source, halide_buffer_t *destination) {
  if (source == nullptr || destination == nullptr || source->device == 0 ||
      destination->device == 0 || source->device_interface == nullptr ||
      destination->device_interface != source->device_interface ||
      (source->host != nullptr && source->host_dirty())) {
    return halide_error_code_device_buffer_copy_failed;
  }
  const int result =
      halide_buffer_copy(nullptr, source, destination->device_interface, destination);
  if (result == halide_error_code_success) {
    // Counted by residency. A device-only region binds only to a buffer with
    // no CPU address (see RESIDENCY ROLES), so a CPU address marks host-visible
    // memory: host-visible -> device-only is an upload, device-only ->
    // host-visible a readback, anything else a device-to-device copy.
    const bool source_host_visible = source->host != nullptr;
    const bool destination_host_visible = destination->host != nullptr;
    const GpuTransferKind kind =
        source_host_visible && !destination_host_visible   ? GpuTransferKind::kHostToDevice
        : !source_host_visible && destination_host_visible ? GpuTransferKind::kDeviceToHost
                                                           : GpuTransferKind::kDeviceToDevice;
    gpu_transfer_note(kind, static_cast<uint64_t>(destination->size_in_bytes()));
  }
  return result;
}

RawDecodeLaneIdentifier raw_persistent_device_arena_current_lane_identifier() {
  // On Apple this must stay VALUE-IDENTICAL to dng_metal_context.cpp's
  // sticky-queue key (reinterpret_cast<uintptr_t>(pthread_self())), so arena
  // identity and queue identity cannot disagree. The render-parameter cache
  // derives its lane key by calling this function.
  //
  // PLATFORM SHAPE: reinterpret_cast is only legal here when pthread_t is a
  // pointer type (Apple, glibc). On bionic pthread_t is `long`, an
  // integral-to-integral reinterpret_cast, which is ill-formed; on Windows
  // there is no pthread_t at all. So:
  //   - Windows: the OS thread id, an integer already.
  //   - Everything else: the object representation of pthread_self() copied
  //     into the identifier. For a pointer-typed pthread_t that is bit-for-bit
  //     the same value the reinterpret_cast produced, which is what preserves
  //     the Apple invariant above; for an integral pthread_t it is the value
  //     itself. Either way the only property the arena needs holds: distinct
  //     live threads get distinct identifiers.
#if defined(_WIN32)
  return static_cast<RawDecodeLaneIdentifier>(::GetCurrentThreadId());
#else
  pthread_t self = pthread_self();
  static_assert(sizeof(self) <= sizeof(RawDecodeLaneIdentifier),
                "pthread_t must fit in RawDecodeLaneIdentifier");
  RawDecodeLaneIdentifier identifier = 0;
  std::memcpy(&identifier, &self, sizeof(self));
  return identifier;
#endif
}

uint64_t raw_persistent_device_arena_allocation_count() {
  return g_allocation_count.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_growth_reallocation_count() {
  return g_growth_reallocation_count.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_binding_count() {
  return g_binding_count.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_resident_device_bytes() {
  return g_resident_device_bytes.load(std::memory_order_relaxed);
}

size_t raw_persistent_device_arena_live_lane_count() {
  return g_live_lane_count.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_lane_denied_count() {
  return g_lane_denied_count.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_binding_unavailable_count() {
  return g_binding_unavailable_count.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_shrink_call_count() {
  return g_shrink_call_count.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_shrink_lanes_released() {
  return g_shrink_lanes_released.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_shrink_lanes_refused() {
  return g_shrink_lanes_refused.load(std::memory_order_relaxed);
}

uint64_t raw_persistent_device_arena_shrink_bytes_released() {
  return g_shrink_bytes_released.load(std::memory_order_relaxed);
}

void raw_persistent_device_arena_configure_lane_count(size_t lane_count) {
  // Records the budget only; nothing is pre-allocated, because a thread
  // identity does not exist before the thread runs. A lane whose
  // index now sits above the budget releases its OWN regions at the start of
  // its next decode and then takes today's path — lanes are never destroyed
  // from another thread, mirroring DecodeSlotPool::trim_free_surplus_locked
  // (decode_context.h). Cannot fail.
  size_t clamped = lane_count < 1 ? size_t{1} : lane_count;
  if (clamped > kRawDeviceArenaMaximumLaneCount) {
    clamped = kRawDeviceArenaMaximumLaneCount;
  }
  g_configured_lane_count.store(clamped, std::memory_order_relaxed);
}

RawDeviceArenaRegionBinding::RawDeviceArenaRegionBinding(
    RawPersistentDeviceArena *arena, halide_buffer_t *halide_buffer,
    RawDeviceArenaRegion region, size_t required_byte_count)
    : arena_(arena), halide_buffer_(halide_buffer) {
  // A null arena is the normal no-arena answer, not an error: the binding
  // simply reports false and the caller uses the buffer as it would today.
  if (arena_ == nullptr || halide_buffer_ == nullptr) return;
  bound_ = arena_->bind_region(halide_buffer_, region, required_byte_count);
  if (bound_) return;
  // An arena exists but gave no binding: the caller falls back to a Halide
  // upload. Counted every time, logged once per thread per region.
  g_binding_unavailable_count.fetch_add(1, std::memory_order_relaxed);
  const size_t region_index = static_cast<size_t>(region);
  if (region_index < kRawDeviceArenaRegionCount &&
      !t_thread_exit_hook.binding_unavailable_logged[region_index]) {
    t_thread_exit_hook.binding_unavailable_logged[region_index] = true;
    log_arena_event("binding_unavailable", raw_persistent_device_arena_current_lane_identifier(),
                    region_name(region), required_byte_count);
  }
}

RawDeviceArenaRegionBinding::~RawDeviceArenaRegionBinding() {
  if (!bound_) return;
  // Detach, never device-free (invariant I-D). This runs on every exit path of
  // the owning scope, which is the whole point of the RAII form.
  arena_->detach_region(halide_buffer_);
}

namespace {

// INTENTIONALLY LEAKED: GPU teardown runs from static destructors / atexit,
// after a function-local static mutex in this TU would already have been
// destroyed.
std::mutex &lane_map_lock() {
  static std::mutex *lock = new std::mutex();
  return *lock;
}

struct LaneRegistryEntry {
  RawPersistentDeviceArena *arena = nullptr;
  size_t lane_index = 0;  // stable while the lane lives; reused after its thread exits
};

// Lane indices of exited threads, smallest first. A new lane takes the smallest
// free index, so indices stay below the number of live lanes.
std::set<size_t> &free_lane_indices() {
  static auto *indices = new std::set<size_t>();
  return *indices;
}

std::unordered_map<RawDecodeLaneIdentifier, LaneRegistryEntry> &lane_map() {
  static auto *map =
      new std::unordered_map<RawDecodeLaneIdentifier, LaneRegistryEntry>();
  return *map;
}

// Device objects of exited threads, waiting for release_retired_lane_objects()
// (see ThreadExitHook). Guarded by lane_map_lock(). Each object is in exactly
// one place, the registry or this list, and moves between them under that lock,
// so no object is freed twice.
struct RetiredRenderParameterCache {
  RawDecodeLaneIdentifier lane_identifier = 0;  // the exited thread's
  RenderParameterUploadCache *cache = nullptr;
};

struct RetiredLaneObjects {
  std::vector<RawPersistentDeviceArena *> arenas;
  std::vector<RetiredRenderParameterCache> render_parameter_caches;
};

RetiredLaneObjects &retired_lane_objects() {
  static auto *objects = new RetiredLaneObjects();
  return *objects;
}

// Caller holds lane_map_lock().
RetiredLaneObjects take_retired_lane_objects() {
  RetiredLaneObjects taken;
  std::swap(taken, retired_lane_objects());
  return taken;
}

// Frees the device memory of retired objects (each arena logs event=release per
// region). Returns the arena bytes released. Never called from a thread-exit
// destructor.
uint64_t release_retired_lane_objects(RetiredLaneObjects &objects) {
  uint64_t bytes_released = 0;
  for (RawPersistentDeviceArena *arena : objects.arenas) {
    bytes_released += arena->resident_device_bytes();
    delete arena;  // destructor releases every region
    g_arena_count.fetch_sub(1, std::memory_order_relaxed);
  }
  for (const RetiredRenderParameterCache &retired : objects.render_parameter_caches) {
    delete retired.cache;  // destructor releases every cached buffer
  }
  objects = RetiredLaneObjects{};
  return bytes_released;
}

void retire_exited_lane(RawDecodeLaneIdentifier lane_identifier) {
  // Registry bookkeeping only; see NO GPU CALL IN THE DESTRUCTOR. The two
  // locks are taken one after the other, never nested.
  RenderParameterUploadCache *cache = render_parameter_cache_detach_lane(lane_identifier);
  std::lock_guard<std::mutex> guard(lane_map_lock());
  if (cache != nullptr) {
    retired_lane_objects().render_parameter_caches.push_back({lane_identifier, cache});
  }
  auto &map = lane_map();
  auto found = map.find(lane_identifier);
  // No entry: device teardown (release_all_lanes) already released this lane,
  // or the thread never got one (over the budget).
  if (found == map.end()) return;
  if (found->second.arena->has_live_binding()) {
    // Unreachable while bindings are scoped to a decode; if it happens, the
    // lane is kept (freeing it would dangle the binding) and stays visible.
    std::fprintf(stderr,
                 "[RawPersistentDeviceArena] event=lane_exit_refused "
                 "reason=live_binding lane_identifier=0x%llx\n",
                 static_cast<unsigned long long>(lane_identifier));
    std::fflush(stderr);
    return;
  }
  free_lane_indices().insert(found->second.lane_index);
  retired_lane_objects().arenas.push_back(found->second.arena);
  map.erase(found);
  g_live_lane_count.store(map.size(), std::memory_order_relaxed);
}

// One line per thread per kind (the counter counts every refusal): the decode
// still succeeds, through the Halide upload instead of the arena.
void note_lane_denied(const char *event, bool &logged_for_this_thread,
                      RawDecodeLaneIdentifier lane_identifier, size_t budget) {
  g_lane_denied_count.fetch_add(1, std::memory_order_relaxed);
  if (logged_for_this_thread) return;
  logged_for_this_thread = true;
  std::fprintf(stderr,
               "[RawPersistentDeviceArena] event=%s lane_identifier=0x%llx "
               "live_lanes=%zu budget=%zu\n",
               event, static_cast<unsigned long long>(lane_identifier),
               g_live_lane_count.load(std::memory_order_relaxed), budget);
  std::fflush(stderr);
}

}  // namespace

void raw_persistent_device_arena_register_current_thread() {
  if (t_thread_exit_hook.armed) return;
  t_thread_exit_hook.lane_identifier = raw_persistent_device_arena_current_lane_identifier();
  t_thread_exit_hook.armed = true;
}

RenderParameterUploadCache *raw_persistent_device_arena_take_retired_render_parameter_cache(
    RawDecodeLaneIdentifier lane_identifier) {
  std::lock_guard<std::mutex> guard(lane_map_lock());
  auto &caches = retired_lane_objects().render_parameter_caches;
  if (caches.empty()) return nullptr;
  // Same choice rule as for arenas: the cache last used under this thread
  // identifier (its entries most likely match this thread's parameters), else
  // the most recently retired one. Entries are content-keyed, so any is correct.
  auto chosen = caches.end() - 1;
  for (auto candidate = caches.begin(); candidate != caches.end(); ++candidate) {
    if (candidate->lane_identifier == lane_identifier) {
      chosen = candidate;
      break;
    }
  }
  RenderParameterUploadCache *cache = chosen->cache;
  caches.erase(chosen);
  return cache;
}

RawPersistentDeviceArena::RawPersistentDeviceArena(
    RawDecodeLaneIdentifier lane_identifier)
    : lane_identifier_(lane_identifier) {}

RawPersistentDeviceArena::~RawPersistentDeviceArena() { release_all_regions(); }

void RawPersistentDeviceArena::drop_region_binding(ArenaRegionStorage &storage) {
  if (storage.bound_halide_buffer == nullptr) return;
  gpu_device_allocation_detach(storage.bound_halide_buffer);
  storage.bound_halide_buffer = nullptr;
  live_binding_count_.fetch_sub(1, std::memory_order_relaxed);
}

bool RawPersistentDeviceArena::ensure_region_allocation(RawDeviceArenaRegion region,
                                                        size_t required_byte_count,
                                                        bool host_visible) {
  ArenaRegionStorage &storage = regions_[static_cast<size_t>(region)];
  if (storage.unavailable) return false;
  if (ensure_storage_allocation(storage, region_name(region), required_byte_count,
                                host_visible)) {
    return true;
  }
  // Allocation failure degrades to no arena for this region, never to a
  // decode error.
  storage.unavailable = true;
  return false;
}

bool RawPersistentDeviceArena::ensure_storage_allocation(ArenaRegionStorage &storage,
                                                         const char *storage_name,
                                                         size_t required_byte_count,
                                                         bool host_visible) {
  GpuDeviceAllocation &current = storage.allocation;
  if (current.buffer != 0 && current.byte_count >= required_byte_count &&
      current.host_visible == host_visible) {
    return true;
  }

  // A region changes visibility only when the capability record's effective
  // answer changes (a test flipping the memory-model override); that is
  // counted as a growth reallocation, never as a first allocation.
  const bool is_growth = current.buffer != 0;

  // A region carries at most one live binding, because a lane is
  // single-threaded by construction. Drop it before the memory under it goes
  // away, then free the old memory before allocating the new (lower peak).
  drop_region_binding(storage);
  g_resident_device_bytes.fetch_sub(current.byte_count, std::memory_order_relaxed);
  gpu_device_allocation_release(&current);

  const size_t allocation_byte_count = round_up_to_arena_alignment(required_byte_count);
  if (!gpu_device_allocation_create(allocation_byte_count, host_visible, &current)) {
    log_arena_event("binding_failure", lane_identifier_, storage_name, required_byte_count);
    return false;
  }
  g_resident_device_bytes.fetch_add(allocation_byte_count, std::memory_order_relaxed);

  // A growth reallocation is counted SEPARATELY and never folded into the
  // allocation count, so the first-decode check stays judgeable.
  if (is_growth) {
    g_growth_reallocation_count.fetch_add(1, std::memory_order_relaxed);
    log_arena_event("growth_reallocation", lane_identifier_, storage_name, allocation_byte_count);
  } else {
    g_allocation_count.fetch_add(1, std::memory_order_relaxed);
    log_arena_event("allocation", lane_identifier_, storage_name, allocation_byte_count);
  }
  return true;
}

bool RawPersistentDeviceArena::bind_opcode_chain_slot(halide_buffer_t *halide_buffer,
                                                      size_t required_byte_count) {
  if (halide_buffer == nullptr || required_byte_count == 0 || halide_buffer->device != 0 ||
      halide_buffer->host != nullptr) {
    return false;
  }
  size_t slot_index = 0;
  while (slot_index < opcode_chain_slots_.size() &&
         opcode_chain_slots_[slot_index].bound_halide_buffer != nullptr) {
    ++slot_index;
  }
  if (slot_index == opcode_chain_slots_.size()) opcode_chain_slots_.emplace_back();
  ArenaRegionStorage &slot = opcode_chain_slots_[slot_index];
  const bool host_visible = gpu_buffer_role_is_host_visible(GpuBufferRole::kReadback);
  if (!ensure_storage_allocation(slot, kOpcodeChainSlotName, required_byte_count, host_visible)) {
    return false;
  }
  if (gpu_device_allocation_wrap(halide_buffer, slot.allocation) != 0) {
    log_arena_event("binding_failure", lane_identifier_, kOpcodeChainSlotName,
                    required_byte_count);
    return false;
  }
  slot.bound_halide_buffer = halide_buffer;
  // RELEASE, for the same reason as in bind_region.
  live_binding_count_.fetch_add(1, std::memory_order_release);
  g_binding_count.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool RawPersistentDeviceArena::bind_region(halide_buffer_t *halide_buffer,
                                           RawDeviceArenaRegion region,
                                           size_t required_byte_count) {
  if (halide_buffer == nullptr || required_byte_count == 0) return false;
  const size_t index = static_cast<size_t>(region);
  if (index >= kRawDeviceArenaRegionCount) return false;
  ArenaRegionStorage &storage = regions_[index];
  if (storage.unavailable) return false;

  // Wrapping REQUIRES a null device field. A buffer that already carries
  // device memory is not ours to rebind; the caller keeps today's path.
  if (halide_buffer->device != 0) return false;

  // A device-only allocation has no CPU address: a host-backed buffer bound
  // to it would send Halide's host<->device copy through a null address.
  // Refused before allocating; the caller keeps today's path.
  const bool host_visible =
      gpu_buffer_role_is_host_visible(raw_device_arena_region_role(region));
  if (!host_visible && halide_buffer->host != nullptr) return false;

  if (!ensure_region_allocation(region, required_byte_count, host_visible)) return false;

  // A still-live binding of another buffer on the SAME region (no growth
  // happened) must be detached and decremented too, otherwise
  // live_binding_count_ drifts permanently positive and
  // raw_persistent_device_arena_release_all_lanes() refuses forever.
  if (storage.bound_halide_buffer != nullptr && storage.bound_halide_buffer != halide_buffer) {
    drop_region_binding(storage);
  }

  if (gpu_device_allocation_wrap(halide_buffer, storage.allocation) != 0) {
    // Wrap failure leaves halide_buffer untouched and the region intact for
    // the next attempt; the call site proceeds un-wrapped, exactly as today.
    log_arena_event("binding_failure", lane_identifier_, region_name(region),
                    required_byte_count);
    return false;
  }

  storage.bound_halide_buffer = halide_buffer;
  // RELEASE, paired with the ACQUIRE load in has_live_binding(). WHAT THIS
  // CLOSES: a binding established BEFORE another thread's has_live_binding()
  // read is guaranteed visible to that read, so an idle shrink can no longer
  // miss an already-live binding through staleness alone. WHAT IT DOES NOT
  // CLOSE: a binding that starts AFTER the read is still unseen. This is not a
  // lock; only the caller-side quiescence precondition (header clause (e))
  // excludes that case.
  live_binding_count_.fetch_add(1, std::memory_order_release);
  g_binding_count.fetch_add(1, std::memory_order_relaxed);
  return true;
}

int RawPersistentDeviceArena::flush_region_host_writes(RawDeviceArenaRegion region,
                                                       size_t byte_count) {
  return gpu_device_allocation_flush_host_writes(
      regions_[static_cast<size_t>(region)].allocation, byte_count);
}

void *RawPersistentDeviceArena::ensure_region_host_pointer(
    RawDeviceArenaRegion region, size_t required_byte_count) {
  if (required_byte_count == 0) return nullptr;
  if (static_cast<size_t>(region) >= kRawDeviceArenaRegionCount) return nullptr;
  if (!gpu_buffer_role_is_host_visible(raw_device_arena_region_role(region))) return nullptr;
  if (!ensure_region_allocation(region, required_byte_count, true)) return nullptr;
  return regions_[static_cast<size_t>(region)].allocation.host;
}

void RawPersistentDeviceArena::detach_region(halide_buffer_t *halide_buffer) {
  if (halide_buffer == nullptr) return;
  for (size_t i = 0; i < kRawDeviceArenaRegionCount; ++i) {
    if (regions_[i].bound_halide_buffer != halide_buffer) continue;
    // Detach drops the binding and leaves the device buffer alive;
    // halide_device_free here would destroy the arena region (invariant I-D).
    drop_region_binding(regions_[i]);
    return;
  }
  for (ArenaRegionStorage &slot : opcode_chain_slots_) {
    if (slot.bound_halide_buffer != halide_buffer) continue;
    drop_region_binding(slot);
    return;
  }
}

bool RawPersistentDeviceArena::owns_buffer(
    const halide_buffer_t *halide_buffer) const {
  if (halide_buffer == nullptr) return false;
  for (size_t i = 0; i < kRawDeviceArenaRegionCount; ++i) {
    if (regions_[i].bound_halide_buffer == halide_buffer) return true;
  }
  for (const ArenaRegionStorage &slot : opcode_chain_slots_) {
    if (slot.bound_halide_buffer == halide_buffer) return true;
  }
  return false;
}

bool RawPersistentDeviceArena::has_live_binding() const {
  // ACQUIRE, paired with the RELEASE increment in bind_region(); see that
  // site's comment for exactly which race this closes and which it does not.
  return live_binding_count_.load(std::memory_order_acquire) > 0;
}

void RawPersistentDeviceArena::release_storage(ArenaRegionStorage &storage,
                                               const char *storage_name) {
  drop_region_binding(storage);
  if (storage.allocation.buffer != 0) {
    const size_t byte_count = storage.allocation.byte_count;
    gpu_device_allocation_release(&storage.allocation);
    g_resident_device_bytes.fetch_sub(byte_count, std::memory_order_relaxed);
    log_arena_event("release", lane_identifier_, storage_name, byte_count);
  }
  // A released region may be allocated again on a later bind; the
  // unavailable latch exists to stop retrying a FAILING allocation, not to
  // retire a healthy region.
  storage.unavailable = false;
}

void RawPersistentDeviceArena::release_all_regions() {
  for (size_t i = 0; i < kRawDeviceArenaRegionCount; ++i) {
    release_storage(regions_[i], region_name(static_cast<RawDeviceArenaRegion>(i)));
  }
  for (ArenaRegionStorage &slot : opcode_chain_slots_) {
    release_storage(slot, kOpcodeChainSlotName);
  }
}

uint64_t RawPersistentDeviceArena::resident_device_bytes() const {
  uint64_t total = 0;
  for (size_t i = 0; i < kRawDeviceArenaRegionCount; ++i) {
    total += static_cast<uint64_t>(regions_[i].allocation.byte_count);
  }
  for (const ArenaRegionStorage &slot : opcode_chain_slots_) {
    total += static_cast<uint64_t>(slot.allocation.byte_count);
  }
  return total;
}

RawPersistentDeviceArena *raw_persistent_device_arena_for_current_lane() {
  // Device selection CREATES the device when absent. A plain "does a device
  // exist yet" check cannot be used here: the device is created lazily inside
  // the first kernel dispatch, which happens LATER in the decode than this
  // first-touch call, so on a lane's very first decode it would answer "no"
  // and that decode would silently run unarened. This is only reached on the
  // GPU decode path, where device creation is imminent and intended. A system
  // without a usable GPU still yields nullptr here, the normal no-arena answer.
  if (!dng_halide_select_gpu_device()) return nullptr;
  raw_persistent_device_arena_register_current_thread();

  const RawDecodeLaneIdentifier lane =
      raw_persistent_device_arena_current_lane_identifier();
  const size_t budget = lane_count_budget();

  RawPersistentDeviceArena *arena = nullptr;
  bool surplus_lane = false;

  {
    // The lock covers map lookup, insertion and bookkeeping ONLY, and is
    // released before the caller does any GPU work (invariant I-B). The
    // returned arena is touched only by its own lane, so it needs no lock of
    // its own (invariant I-A: one lane key, one owner, raw pointer handed only
    // to the calling thread's own entry).
    std::lock_guard<std::mutex> guard(lane_map_lock());
    auto &map = lane_map();
    auto found = map.find(lane);
    if (found != map.end()) {
      arena = found->second.arena;
      // lane_index is fixed while the lane lives, so a later shrink of the
      // budget deterministically marks the same lanes surplus, and a later
      // growth of the budget lets them back in.
      surplus_lane = found->second.lane_index >= budget;
    } else {
      if (map.size() >= budget) {
        // Beyond the ceiling: this lane gets no arena and takes today's
        // behaviour, which is always correct and merely slower.
        note_lane_denied("lane_budget_exceeded", t_thread_exit_hook.lane_budget_exceeded_logged,
                         lane, budget);
        return nullptr;
      }
      // The smallest index an exited thread gave back, else the next one: the
      // live indices are then always 0 .. live lanes - 1 plus the free ones.
      auto &retired_arenas = retired_lane_objects().arenas;
      RawPersistentDeviceArena *created = nullptr;
      if (!retired_arenas.empty()) {
        // Which retired arena: the one last used under this same thread
        // identifier (an OS that reuses thread identifiers usually reuses
        // them for the same kind of work, so its regions already fit), else
        // the one holding the most bytes (most likely to fit without a growth
        // reallocation). A sizing choice only; any retired arena is correct.
        auto chosen = retired_arenas.begin();
        for (auto candidate = retired_arenas.begin(); candidate != retired_arenas.end();
             ++candidate) {
          if ((*candidate)->lane_identifier() == lane) {
            chosen = candidate;
            break;
          }
          if ((*candidate)->resident_device_bytes() > (*chosen)->resident_device_bytes()) {
            chosen = candidate;
          }
        }
        created = *chosen;
        retired_arenas.erase(chosen);
        created->adopt_lane(lane);
      } else {
        created = new (std::nothrow) RawPersistentDeviceArena(lane);
        if (created == nullptr) return nullptr;
        g_arena_count.fetch_add(1, std::memory_order_relaxed);
        // Rare by construction (only when no retired arena exists): the arena
        // count printed here is never above the live lanes printed with it.
        std::fprintf(stderr,
                     "[RawPersistentDeviceArena] event=lane_created lane_identifier=0x%llx "
                     "live_lanes=%zu arena_count=%llu\n",
                     static_cast<unsigned long long>(lane), map.size() + 1,
                     static_cast<unsigned long long>(
                         g_arena_count.load(std::memory_order_relaxed)));
        std::fflush(stderr);
      }
      auto &free_indices = free_lane_indices();
      size_t lane_index = map.size();
      if (!free_indices.empty()) {
        lane_index = *free_indices.begin();
        free_indices.erase(free_indices.begin());
      }
      map[lane] = LaneRegistryEntry{created, lane_index};
      g_live_lane_count.store(map.size(), std::memory_order_relaxed);
      return created;
    }
  }

  if (surplus_lane) {
    // A lane marked surplus releases its OWN buffers at the start of its next
    // decode, before any binding, and then takes today's path. The release
    // runs with no lock held and only ever on the owning thread. A lane asked
    // again inside a decode (a later stage, or a second opcode chain) still
    // holds that decode's bindings: they stay live, and the release happens
    // at the lane's next call with none.
    if (!arena->has_live_binding()) arena->release_all_regions();
    note_lane_denied("surplus_lane", t_thread_exit_hook.surplus_lane_logged, lane, budget);
    return nullptr;
  }
  return arena;
}

void raw_persistent_device_arena_release_all_lanes() {
  // Test/reset entry. Every lane's regions are released here rather than by
  // their owning threads, which is safe only because callers use this between
  // decodes to establish a known baseline; it is not a concurrent teardown
  // path.
  //
  // QUIESCENCE GUARD: deleting another thread's arena while that thread still
  // holds a live RawDeviceArenaRegionBinding would dangle the binding's
  // pointer (its destructor would call detach_region on freed memory). Refuse
  // the whole call mechanically whenever any lane reports has_live_binding().
  std::lock_guard<std::mutex> guard(lane_map_lock());
  auto &map = lane_map();
  for (const auto &entry : map) {
    if (entry.second.arena != nullptr && entry.second.arena->has_live_binding()) {
      std::fprintf(stderr,
                   "[RawPersistentDeviceArena] event=release_all_lanes_refused "
                   "reason=live_binding lane_identifier=0x%llx\n",
                   static_cast<unsigned long long>(entry.first));
      std::fflush(stderr);
      return;
    }
  }
  for (auto &entry : map) {
    delete entry.second.arena;  // destructor releases every region
    g_arena_count.fetch_sub(1, std::memory_order_relaxed);
  }
  map.clear();
  free_lane_indices().clear();
  RetiredLaneObjects retired = take_retired_lane_objects();
  release_retired_lane_objects(retired);
  g_live_lane_count.store(0, std::memory_order_relaxed);
}

RawArenaShrinkOutcome raw_persistent_device_arena_shrink_to_lane_floor(size_t floor) {
  g_shrink_call_count.fetch_add(1, std::memory_order_relaxed);
  // IDLE RELEASE. The full contract — floor semantics, the legal zero floor,
  // the all-zeros no-op, "objects are never destroyed", and the caller-side
  // quiescence precondition — is stated once on the declaration in
  // raw_persistent_device_arena.h and is not restated here.
  //
  // Each lane goes through the SAME release_all_regions() the surplus-lane path
  // in raw_persistent_device_arena_for_current_lane() calls: it detaches (never
  // device-frees, invariant I-D), frees the device buffer, decrements
  // g_resident_device_bytes, logs an event=release line per region, and clears
  // `unavailable` so a later bind re-allocates rather than staying retired.
  //
  // LOCK NOTE: release_all_regions() calls the GPU API while lane_map_lock() is
  // held. That is not GPU work — it frees buffers with no live binding and no
  // in-flight work, both guaranteed by the caller's quiescence precondition
  // plus the has_live_binding() backstop below. Holding the lock across the
  // release is what PREVENTS a concurrently-arriving for_current_lane() from
  // observing a half-released arena. Do not change this without replacing
  // that guarantee.
  RawArenaShrinkOutcome outcome;

  std::lock_guard<std::mutex> guard(lane_map_lock());
  // Lanes whose threads exited have no owner left: released whatever the
  // floor, and counted as released lanes.
  RetiredLaneObjects retired = take_retired_lane_objects();
  for (RawPersistentDeviceArena *arena : retired.arenas) {
    if (arena->resident_device_bytes() > 0) ++outcome.lanes_released;
  }
  outcome.bytes_released += release_retired_lane_objects(retired);
  for (auto &entry : lane_map()) {
    auto *arena = entry.second.arena;
    if (arena == nullptr) continue;
    // Lanes in excess of the floor ONLY; lane_index is fixed while the lane
    // lives, so the candidate set is deterministic across calls.
    if (entry.second.lane_index < floor) continue;
    // Already released: not a release. Counting it would make lanes_released
    // report "lanes visited" rather than "lanes that gave bytes back", and
    // the degenerate case (c) would stop being all-zeros.
    if (arena->resident_device_bytes() == 0) continue;
    if (arena->has_live_binding()) {
      ++outcome.lanes_refused;
      std::fprintf(stderr,
                   "[RawPersistentDeviceArena] event=shrink_lane_refused "
                   "reason=live_binding lane_identifier=0x%llx\n",
                   static_cast<unsigned long long>(entry.first));
      std::fflush(stderr);
      continue;
    }
    outcome.bytes_released += arena->resident_device_bytes();
    arena->release_all_regions();
    ++outcome.lanes_released;
  }

  // One fetch_add each, after the loop: the counters are a report, never a
  // running commentary another thread could read mid-pass.
  g_shrink_lanes_released.fetch_add(static_cast<uint64_t>(outcome.lanes_released),
                                    std::memory_order_relaxed);
  g_shrink_lanes_refused.fetch_add(static_cast<uint64_t>(outcome.lanes_refused),
                                   std::memory_order_relaxed);
  g_shrink_bytes_released.fetch_add(outcome.bytes_released, std::memory_order_relaxed);

  std::fprintf(stderr,
               "[RawPersistentDeviceArena] event=shrink_to_lane_floor "
               "floor=%zu lanes_released=%zu lanes_refused=%zu "
               "bytes_released=%llu\n",
               floor, outcome.lanes_released, outcome.lanes_refused,
               static_cast<unsigned long long>(outcome.bytes_released));
  std::fflush(stderr);
  return outcome;
}

size_t raw_persistent_device_arena_resident_lane_count() {
  // DERIVED, not cached (see the header). Walks the map under its lock and
  // counts arenas that actually hold device bytes.
  size_t count = 0;
  std::lock_guard<std::mutex> guard(lane_map_lock());
  for (const auto &entry : lane_map()) {
    if (entry.second.arena == nullptr) continue;
    if (entry.second.arena->resident_device_bytes() > 0) ++count;
  }
  return count;
}

}  // namespace ceyx
