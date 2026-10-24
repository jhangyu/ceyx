#include "dng_halide_device.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "gpu_capability.h"
#include "raw_persistent_device_arena.h"
#include "render_parameter_upload_cache.h"

// W5 (2026-08-21, Windows port): Vulkan is the GPU backend on Android, Windows
// and Linux (see CMakeLists.txt AOT_TARGET), so every "Vulkan backend" guard in
// this file covers all three. There is no CPU fallback route
// in the pipeline (dng_pipeline.cpp requireGpuBackend), so a platform that
// falls through to kUnsupported cannot decode at all.
#if defined(__APPLE__)
#include "HalideRuntimeMetal.h"
#include "dng_metal_context.h"  // ceyx strong override of the weak Halide Metal context hooks
#elif defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
// Types only: every Vulkan entry point is resolved through the loader the
// Halide runtime itself uses (halide_vulkan_get_symbol), so ceyx calls no
// Vulkan prototype and adds no link dependency. Included before the Halide
// header, whose handle typedefs step aside when vulkan.h is present.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "HalideRuntimeVulkan.h"
// Not declared in any public Halide v21.0.0 header; all three are extern "C"
// WEAK definitions in the Vulkan runtime linked on every Vulkan leg
// (halide_runtime_fork/upstream/vulkan_interface.h for the symbol loader).
extern "C" bool halide_vulkan_is_initialized();
extern "C" int halide_vulkan_release_unused_device_allocations(void *user_context);
extern "C" void *halide_vulkan_get_symbol(void *user_context, const char *name);
// Halide Vulkan runtime fork (native/halide_runtime_fork): makes the next
// context creation take exactly the physical device with this 16-byte
// VkPhysicalDeviceIDProperties::deviceUUID (no match = context creation fails).
extern "C" void halide_vulkan_set_device_uuid(const uint8_t *uuid);
// Halide Vulkan runtime fork: the memory model its host-visible memory-type
// rule matches (halide_runtime_fork/vulkan.cpp note 11).
extern "C" void halide_vulkan_set_unified_memory_model(bool unified_memory);
#endif
#if defined(CEYX_HALIDE_METAL_BACKEND)
// src/pipeline/metal_pipeline_archive.cpp (the Metal pipeline cache).
extern "C" int dng_metal_pipeline_cache_save(void);
#endif

namespace {

enum class GpuBackend { kMetal, kVulkan, kUnsupported };

GpuBackend resolve_backend() {
    const char* env = std::getenv("DNG_GPU_BACKEND");
    if (env) {
        if (env[0] == 'm' || env[0] == 'M') return GpuBackend::kMetal;
        if (env[0] == 'v' || env[0] == 'V') return GpuBackend::kVulkan;
        return GpuBackend::kUnsupported;
    }
#if defined(__APPLE__)
    return GpuBackend::kMetal;
#elif defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    return GpuBackend::kVulkan;
#else
    return GpuBackend::kUnsupported;
#endif
}

GpuBackend cached_backend() {
    static const GpuBackend b = resolve_backend();
    return b;
}

#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
// Vulkan adapter of the GPU capability record (gpu_capability.h). Enumerates
// with a short-lived instance of its own, applies the shared selector, tells
// Halide the chosen device's UUID, and publishes the record. Runs before the
// Halide runtime creates its own Vulkan context (decode entry, via
// dng_halide_gpu_available()).
struct VulkanDeviceFacts {
    ceyx::GpuDeviceCandidate candidate;
    ceyx::GpuCapabilityRecord record;  // the adapter's raw facts for this device
};

template <typename Function>
Function vulkan_instance_function(PFN_vkGetInstanceProcAddr get_instance_proc_address,
                                  VkInstance instance, const char *name) {
    return reinterpret_cast<Function>(get_instance_proc_address(instance, name));
}

ceyx::GpuDeviceType vulkan_device_type(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return ceyx::GpuDeviceType::kIntegrated;
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return ceyx::GpuDeviceType::kDiscrete;
    default:                                     return ceyx::GpuDeviceType::kOther;
    }
}

bool select_vulkan_device_and_publish() {
    const ceyx::GpuDevicePreference preference = ceyx::begin_gpu_device_selection();
    auto get_instance_proc_address = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        halide_vulkan_get_symbol(nullptr, "vkGetInstanceProcAddr"));
    if (get_instance_proc_address == nullptr) return false;

    // Vulkan 1.1 when the loader offers it (vkGetPhysicalDeviceMemoryProperties2
    // is core there); a 1.0 loader rejects a higher apiVersion, so ask first.
    uint32_t instance_version = VK_API_VERSION_1_0;
    auto enumerate_instance_version =
        vulkan_instance_function<PFN_vkEnumerateInstanceVersion>(
            get_instance_proc_address, VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (enumerate_instance_version != nullptr) {
        enumerate_instance_version(&instance_version);
    }
    const bool instance_is_1_1 = instance_version >= VK_API_VERSION_1_1;

    VkApplicationInfo application_info{};
    application_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application_info.pApplicationName = "ceyx_gpu_device_selector";
    application_info.apiVersion = instance_is_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;
    VkInstanceCreateInfo instance_info{};
    instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instance_info.pApplicationInfo = &application_info;
    auto create_instance = vulkan_instance_function<PFN_vkCreateInstance>(
        get_instance_proc_address, VK_NULL_HANDLE, "vkCreateInstance");
    VkInstance instance = VK_NULL_HANDLE;
    if (create_instance == nullptr ||
        create_instance(&instance_info, nullptr, &instance) != VK_SUCCESS) {
        return false;
    }

    auto destroy_instance = vulkan_instance_function<PFN_vkDestroyInstance>(
        get_instance_proc_address, instance, "vkDestroyInstance");
    auto enumerate_physical_devices = vulkan_instance_function<PFN_vkEnumeratePhysicalDevices>(
        get_instance_proc_address, instance, "vkEnumeratePhysicalDevices");
    auto get_properties = vulkan_instance_function<PFN_vkGetPhysicalDeviceProperties>(
        get_instance_proc_address, instance, "vkGetPhysicalDeviceProperties");
    auto get_properties_2 =
        instance_is_1_1 ? vulkan_instance_function<PFN_vkGetPhysicalDeviceProperties2>(
                              get_instance_proc_address, instance,
                              "vkGetPhysicalDeviceProperties2")
                        : nullptr;
    auto get_queue_families =
        vulkan_instance_function<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            get_instance_proc_address, instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto get_memory_properties =
        vulkan_instance_function<PFN_vkGetPhysicalDeviceMemoryProperties>(
            get_instance_proc_address, instance, "vkGetPhysicalDeviceMemoryProperties");
    auto get_memory_properties_2 =
        instance_is_1_1 ? vulkan_instance_function<PFN_vkGetPhysicalDeviceMemoryProperties2>(
                              get_instance_proc_address, instance,
                              "vkGetPhysicalDeviceMemoryProperties2")
                        : nullptr;
    auto enumerate_device_extensions =
        vulkan_instance_function<PFN_vkEnumerateDeviceExtensionProperties>(
            get_instance_proc_address, instance, "vkEnumerateDeviceExtensionProperties");

    uint32_t device_count = 0;
    std::vector<VkPhysicalDevice> physical_devices;
    if (enumerate_physical_devices != nullptr &&
        enumerate_physical_devices(instance, &device_count, nullptr) == VK_SUCCESS) {
        physical_devices.resize(device_count);
        const VkResult result =
            enumerate_physical_devices(instance, &device_count, physical_devices.data());
        physical_devices.resize(result == VK_SUCCESS || result == VK_INCOMPLETE ? device_count : 0);
    }

    std::vector<VulkanDeviceFacts> devices(physical_devices.size());
    for (size_t index = 0; index < physical_devices.size(); ++index) {
        const VkPhysicalDevice physical_device = physical_devices[index];
        VulkanDeviceFacts &facts = devices[index];

        VkPhysicalDeviceProperties properties{};
        get_properties(physical_device, &properties);
        facts.candidate.device_type = vulkan_device_type(properties.deviceType);
        facts.candidate.removable = false;  // Vulkan has no portable query

        uint32_t family_count = 0;
        get_queue_families(physical_device, &family_count, nullptr);
        std::vector<VkQueueFamilyProperties> families(family_count);
        get_queue_families(physical_device, &family_count, families.data());
        for (const VkQueueFamilyProperties &family : families) {
            if (family.queueCount > 0 && (family.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) {
                facts.candidate.has_compute = true;
            }
        }

        // deviceUUID is how the Halide runtime fork finds this device in its own
        // VkInstance (enumeration order may differ between instances). A device
        // that cannot report one (Vulkan 1.0) cannot be handed over, so it is
        // not selectable.
        bool has_uuid = false;
        if (get_properties_2 != nullptr && properties.apiVersion >= VK_API_VERSION_1_1) {
            VkPhysicalDeviceIDProperties id_properties{};
            id_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 properties_2{};
            properties_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            properties_2.pNext = &id_properties;
            get_properties_2(physical_device, &properties_2);
            static_assert(sizeof(facts.record.device_uuid) == VK_UUID_SIZE, "uuid size");
            std::memcpy(facts.record.device_uuid, id_properties.deviceUUID, VK_UUID_SIZE);
            facts.record.device_uuid_valid = true;
            has_uuid = true;
        }
        facts.candidate.has_compute = facts.candidate.has_compute && has_uuid;

        bool has_memory_budget = false;
        uint32_t extension_count = 0;
        if (enumerate_device_extensions(physical_device, nullptr, &extension_count, nullptr) ==
            VK_SUCCESS) {
            std::vector<VkExtensionProperties> extensions(extension_count);
            enumerate_device_extensions(physical_device, nullptr, &extension_count,
                                        extensions.data());
            for (const VkExtensionProperties &extension : extensions) {
                if (std::strcmp(extension.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) {
                    has_memory_budget = true;
                }
            }
        }

        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
        budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        VkPhysicalDeviceMemoryProperties memory{};
        const bool read_budget = has_memory_budget && get_memory_properties_2 != nullptr &&
                                 properties.apiVersion >= VK_API_VERSION_1_1;
        if (read_budget) {
            VkPhysicalDeviceMemoryProperties2 memory_2{};
            memory_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
            memory_2.pNext = &budget;
            get_memory_properties_2(physical_device, &memory_2);
            memory = memory_2.memoryProperties;
        } else {
            get_memory_properties(physical_device, &memory);
        }

        ceyx::GpuCapabilityRecord &record = facts.record;
        record.api = "vulkan";
        record.device_type = facts.candidate.device_type;
        std::snprintf(record.device_name, sizeof(record.device_name), "%s",
                      properties.deviceName);
        bool device_local_host_visible = false;
        for (uint32_t type_index = 0; type_index < memory.memoryTypeCount; ++type_index) {
            const VkMemoryPropertyFlags flags = memory.memoryTypes[type_index].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 &&
                (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
                device_local_host_visible = true;
            }
            if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
                record.can_allocate_gpu_visible_host_memory = true;
            }
        }
        // Unified = an integrated device whose device-local memory the CPU can
        // map. A discrete device with a resizable-BAR window stays discrete.
        record.device_reports_unified_memory =
            facts.candidate.device_type == ceyx::GpuDeviceType::kIntegrated &&
            device_local_host_visible;
        // Budget: the largest device-local heap.
        uint32_t largest_heap = memory.memoryHeapCount;
        for (uint32_t heap_index = 0; heap_index < memory.memoryHeapCount; ++heap_index) {
            const VkMemoryHeap &heap = memory.memoryHeaps[heap_index];
            if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 &&
                (largest_heap == memory.memoryHeapCount ||
                 heap.size > memory.memoryHeaps[largest_heap].size)) {
                largest_heap = heap_index;
            }
        }
        if (largest_heap < memory.memoryHeapCount) {
            record.device_memory_budget_bytes =
                read_budget ? budget.heapBudget[largest_heap]
                            : memory.memoryHeaps[largest_heap].size;
        }
    }
    if (destroy_instance != nullptr) destroy_instance(instance, nullptr);

    std::vector<ceyx::GpuDeviceCandidate> candidates;
    for (const VulkanDeviceFacts &facts : devices) candidates.push_back(facts.candidate);
    const int selected = ceyx::select_gpu_device(
        candidates.data(), static_cast<int>(candidates.size()), preference);
    if (selected < 0) return false;
    ceyx::GpuCapabilityRecord record = devices[static_cast<size_t>(selected)].record;
    // Exact pick by deviceUUID (the Halide runtime fork's entry; a type string
    // cannot separate integrated from discrete in Halide v21's matcher, and an
    // index is not stable across VkInstances).
    halide_vulkan_set_device_uuid(record.device_uuid);
    // The AOT kernels are built no_asserts, so a context that cannot open this
    // device would not surface through a kernel's return code. Create the
    // context here (the decode was about to) and fail selection if it cannot.
    struct halide_vulkan_memory_allocator *allocator = nullptr;
    VkInstance halide_instance = VK_NULL_HANDLE;
    VkDevice halide_device = VK_NULL_HANDLE;
    VkPhysicalDevice halide_physical_device = VK_NULL_HANDLE;
    VkQueue halide_queue = VK_NULL_HANDLE;
    uint32_t halide_queue_family = 0;
    VkDebugUtilsMessengerEXT halide_messenger = VK_NULL_HANDLE;
    if (halide_vulkan_acquire_context(nullptr, &allocator, &halide_instance, &halide_device,
                                      &halide_physical_device, &halide_queue,
                                      &halide_queue_family, &halide_messenger, true) != 0) {
        return false;
    }
    halide_vulkan_release_context(nullptr, halide_instance, halide_device, halide_queue,
                                  halide_messenger);

    record.devices_enumerated = static_cast<int32_t>(devices.size());
    ceyx::publish_gpu_capability_record(record);
    // The runtime's host-visible memory-type rule matches the effective memory
    // model (CEYX_GPU_MEMORY_MODEL override included), as the arena does.
    halide_vulkan_set_unified_memory_model(ceyx::gpu_capability_record_snapshot().unified_memory);
    return true;
}

// Live VK_EXT_memory_budget reading of the device the Halide runtime opened:
// heapBudget of the largest device-local heap and heapUsage summed over the
// device-local heaps. False when the runtime has no context yet (never creates
// one) or the device cannot report a budget.
bool query_vulkan_device_local_memory(uint64_t *budget_of_largest_heap, uint64_t *usage_sum) {
    if (!halide_vulkan_is_initialized()) return false;
    struct halide_vulkan_memory_allocator *allocator = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    if (halide_vulkan_acquire_context(nullptr, &allocator, &instance, &device, &physical_device,
                                      &queue, &queue_family, &messenger, false) != 0 ||
        instance == VK_NULL_HANDLE || physical_device == VK_NULL_HANDLE) {
        return false;
    }
    bool answered = false;
    auto get_instance_proc_address = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        halide_vulkan_get_symbol(nullptr, "vkGetInstanceProcAddr"));
    if (get_instance_proc_address != nullptr) {
        auto enumerate_device_extensions =
            vulkan_instance_function<PFN_vkEnumerateDeviceExtensionProperties>(
                get_instance_proc_address, instance, "vkEnumerateDeviceExtensionProperties");
        auto get_memory_properties_2 =
            vulkan_instance_function<PFN_vkGetPhysicalDeviceMemoryProperties2>(
                get_instance_proc_address, instance, "vkGetPhysicalDeviceMemoryProperties2");
        if (get_memory_properties_2 == nullptr) {
            get_memory_properties_2 =
                vulkan_instance_function<PFN_vkGetPhysicalDeviceMemoryProperties2KHR>(
                    get_instance_proc_address, instance, "vkGetPhysicalDeviceMemoryProperties2KHR");
        }
        bool has_memory_budget = false;
        uint32_t extension_count = 0;
        if (enumerate_device_extensions != nullptr && get_memory_properties_2 != nullptr &&
            enumerate_device_extensions(physical_device, nullptr, &extension_count, nullptr) ==
                VK_SUCCESS) {
            std::vector<VkExtensionProperties> extensions(extension_count);
            enumerate_device_extensions(physical_device, nullptr, &extension_count,
                                        extensions.data());
            for (const VkExtensionProperties &extension : extensions) {
                if (std::strcmp(extension.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) {
                    has_memory_budget = true;
                }
            }
        }
        if (has_memory_budget) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
            budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
            VkPhysicalDeviceMemoryProperties2 memory{};
            memory.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
            memory.pNext = &budget;
            get_memory_properties_2(physical_device, &memory);
            uint32_t largest_heap = memory.memoryProperties.memoryHeapCount;
            uint64_t usage = 0;
            for (uint32_t heap_index = 0; heap_index < memory.memoryProperties.memoryHeapCount;
                 ++heap_index) {
                const VkMemoryHeap &heap = memory.memoryProperties.memoryHeaps[heap_index];
                if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) continue;
                usage += budget.heapUsage[heap_index];
                if (largest_heap == memory.memoryProperties.memoryHeapCount ||
                    heap.size > memory.memoryProperties.memoryHeaps[largest_heap].size) {
                    largest_heap = heap_index;
                }
            }
            if (largest_heap < memory.memoryProperties.memoryHeapCount) {
                *budget_of_largest_heap = budget.heapBudget[largest_heap];
                *usage_sum = usage;
                answered = true;
            }
        }
    }
    halide_vulkan_release_context(nullptr, instance, device, queue, messenger);
    return answered;
}

bool select_vulkan_device_once() {
    // Leaked like every lock on the device path (teardown order). A failed
    // selection means no usable Vulkan device; it is not retried.
    static std::mutex *lock = new std::mutex();
    static bool attempted = false;
    static bool selected = false;
    std::lock_guard<std::mutex> guard(*lock);
    if (!attempted) {
        attempted = true;
        selected = select_vulkan_device_and_publish();
    }
    return selected;
}
#endif

} // namespace

const halide_device_interface_t* dng_halide_gpu_device_interface() {
    switch (cached_backend()) {
#if defined(__APPLE__)
    case GpuBackend::kMetal:
        return halide_metal_device_interface();
#endif
#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    case GpuBackend::kVulkan:
        return halide_vulkan_device_interface();
#endif
    default:
        return nullptr;
    }
}

namespace {

// Every device-backed object ceyx itself creates on the GPU device: the arena
// lanes and the parameter cache. They go before the device does (Vulkan: every
// child object of a VkDevice must be destroyed before vkDestroyDevice).
void release_ceyx_device_objects() {
    ceyx::raw_persistent_device_arena_release_all_lanes();
    ceyx::render_parameter_cache_release_all_lanes();
#if defined(CEYX_HALIDE_METAL_BACKEND)
    // Device-release save point of the pipeline cache. The Vulkan fork saves
    // its VkPipelineCache inside halide_vulkan_device_release; the Metal
    // runtime has no such hook, so the Metal archive saves here, on the same
    // two paths (explicit release and process exit).
    (void)dng_metal_pipeline_cache_save();
#endif
}

bool select_backend_device() {
    switch (cached_backend()) {
#if defined(__APPLE__)
    case GpuBackend::kMetal:
        // Device creation selects and publishes the record (dng_metal_context.cpp).
        return ceyx::metal_shared_device_handle_ensure_created() != nullptr;
#endif
#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    case GpuBackend::kVulkan:
        return select_vulkan_device_once();
#endif
    default:
        return false;
    }
}

}  // namespace

bool dng_halide_select_gpu_device() {
    if (!select_backend_device()) return false;
    // Process exit. The Halide Vulkan runtime registers its own device release
    // with atexit when it creates the context, which the selection above did.
    // Exit handlers run in reverse order of registration, so this handler,
    // registered after it, releases ceyx's device objects before the device is
    // destroyed. Same registration on every backend.
    static std::once_flag exit_release_registered;
    std::call_once(exit_release_registered, [] { std::atexit(release_ceyx_device_objects); });
    return true;
}

namespace ceyx {

// Declared in gpu_capability.h; defined beside the selection it triggers.
GpuCapabilityRecord gpu_capability_record() {
    const GpuCapabilityRecord record = gpu_capability_record_snapshot();
    if (record.device_selected) return record;
    // Selecting takes the backend's own lock (Metal pool lock) and then the
    // record lock inside publish; no record lock is held here.
    dng_halide_select_gpu_device();
    return gpu_capability_record_snapshot();
}

}  // namespace ceyx

namespace {

// The backend's live device-memory answer: budget and bytes in use. Returns
// false when the backend cannot report usage (no device, or Vulkan without
// VK_EXT_memory_budget); *budget_bytes then keeps the record's value.
bool read_device_memory_now(uint64_t *budget_bytes, uint64_t *used_bytes) {
    *budget_bytes = ceyx::gpu_capability_record().device_memory_budget_bytes;
    switch (cached_backend()) {
#if defined(__APPLE__)
    case GpuBackend::kMetal:
        return ceyx::metal_device_allocated_bytes(used_bytes);
#endif
#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    case GpuBackend::kVulkan: {
        uint64_t live_budget = 0;
        if (!query_vulkan_device_local_memory(&live_budget, used_bytes)) return false;
        *budget_bytes = live_budget;
        return true;
    }
#endif
    default:
        return false;
    }
}

}  // namespace

namespace ceyx {

uint64_t gpu_device_memory_budget_bytes_now() {
    uint64_t budget_bytes = 0;
    uint64_t used_bytes = 0;
    if (!gpu_capability_record().device_selected) return 0;
    read_device_memory_now(&budget_bytes, &used_bytes);
    return budget_bytes;
}

}  // namespace ceyx

extern "C" CEYX_FFI_EXPORT int32_t ceyx_debug_gpu_device_allocated_bytes(uint64_t *out) {
    uint64_t budget_bytes = 0;
    if (out == nullptr || !ceyx::gpu_capability_record().device_selected) return -1;
    return read_device_memory_now(&budget_bytes, out) ? 0 : -1;
}

bool dng_halide_gpu_available() {
    return dng_halide_gpu_device_interface() != nullptr && dng_halide_select_gpu_device();
}

const char* dng_halide_gpu_backend_name() {
    switch (cached_backend()) {
    case GpuBackend::kMetal:       return "metal";
    case GpuBackend::kVulkan:      return "vulkan";
    case GpuBackend::kUnsupported: return "unsupported";
    }
    return "unknown";
}

namespace {

// True when this process has a GPU device. Never creates one: unguarded, the
// Vulkan release calls would create an instance and device in a process that
// never used the GPU.
bool backend_device_exists() {
    switch (cached_backend()) {
#if defined(__APPLE__)
    case GpuBackend::kMetal:
        return ceyx::metal_shared_device_handle() != nullptr;
#endif
#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    case GpuBackend::kVulkan:
        return halide_vulkan_is_initialized();
#endif
    default:
        return false;
    }
}

}  // namespace

DngDeviceReleaseResult dng_halide_release_unused_device_memory() {
    if (!backend_device_exists()) return DngDeviceReleaseResult::kSkippedUninitialized;
    // The device memory ceyx itself keeps past a decode: the parameter cache
    // (released here) and the arena lanes (funnel step 1). Same on every
    // backend.
    ceyx::render_parameter_cache_release_all_lanes();
    switch (cached_backend()) {
#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    case GpuBackend::kVulkan:
        // The Halide Vulkan runtime pools freed regions in its block allocator;
        // this frees every block left with no live region.
        return halide_vulkan_release_unused_device_allocations(nullptr) == 0
                   ? DngDeviceReleaseResult::kReleased
                   : DngDeviceReleaseResult::kError;
#endif
    default:
        // Halide v21.0.0's Metal runtime keeps no allocation pool:
        // halide_metal_device_free releases the MTLBuffer at once (verified in
        // the Halide v21 Metal runtime source).
        return DngDeviceReleaseResult::kReleased;
    }
}

void dng_halide_release_device() {
    // Halide's AOT contract (HalideRuntime.h, halide_device_release): must be
    // called explicitly. Left to the runtime's own destructor, the release
    // runs from this library's unload at process exit, after the GPU driver
    // may already be torn down (Halide issue 8497; 0xC0000409 in the Intel
    // Vulkan driver on Windows). Every backend acquires its context here with
    // create=false, so this never creates one.
    const halide_device_interface_t* device_interface = dng_halide_gpu_device_interface();
    if (device_interface == nullptr) return;
    if (backend_device_exists()) release_ceyx_device_objects();
    halide_device_release(nullptr, device_interface);
}
