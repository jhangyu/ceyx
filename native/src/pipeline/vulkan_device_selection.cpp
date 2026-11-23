// vulkan_device_selection.cpp — the Vulkan adapter of the GPU capability
// record (gpu_capability.h): picks the device, tells the Halide Vulkan runtime
// fork its UUID and memory model, and publishes the record.
//
// Its own TU, depending only on gpu_capability.cpp and the Halide runtime, so
// every image that links the Vulkan fork links this selection too: the fork's
// first context creation calls ceyx_vulkan_select_device() below
// (halide_runtime_fork/vulkan.cpp note 12), so no process, including the
// kernel tests that link only the runtime and the AOT kernels, opens a device
// or allocates before the device and its memory model are chosen.
#include "vulkan_device_selection.h"

#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "ceyx_ffi_export.h"
#include "gpu_capability.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Types only: every Vulkan entry point is resolved through the loader the
// Halide runtime itself uses (halide_vulkan_get_symbol), so ceyx calls no
// Vulkan prototype and adds no link dependency. Included before the Halide
// header, whose handle typedefs step aside when vulkan.h is present.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "HalideRuntimeVulkan.h"
// Not declared in any public Halide v22.1.0 header; extern "C" WEAK
// definitions in the Vulkan runtime linked on every Vulkan leg
// (halide_runtime_fork/upstream/vulkan_interface.h for the symbol loader).
extern "C" bool halide_vulkan_is_initialized();
extern "C" void *halide_vulkan_get_symbol(void *user_context, const char *name);
// Halide Vulkan runtime fork (native/halide_runtime_fork): makes the next
// context creation take exactly the physical device with this 16-byte
// VkPhysicalDeviceIDProperties::deviceUUID (no match = context creation fails).
extern "C" void halide_vulkan_set_device_uuid(const uint8_t *uuid);
// Halide Vulkan runtime fork: the memory model its host-visible memory-type
// rule matches (halide_runtime_fork/vulkan.cpp note 11).
extern "C" void halide_vulkan_set_unified_memory_model(bool unified_memory);

namespace {

// Vulkan adapter of the GPU capability record (gpu_capability.h). Enumerates
// with a short-lived instance of its own, applies the shared selector, tells
// Halide the chosen device's UUID, and publishes the record. Runs before the
// Halide runtime creates its own Vulkan context: the decode entry
// (dng_halide_gpu_available()) or, first, the runtime itself
// (ceyx_vulkan_select_device()).
struct VulkanDeviceFacts {
    ceyx::GpuDeviceCandidate candidate;
    ceyx::GpuCapabilityRecord record;  // the adapter's raw facts for this device
};

// The adapter the display engine renders with, which the decode device must
// equal: the display surface is created on the decode device's adapter and
// the engine opens it on its own (docs: Windows display design, risk R1).
// Windows adapter: the Ceyx Flutter plugin (ceyx_plugin.dll) records the
// engine's DXGI adapter LUID at registration, before Dart loads this library.
// False = no requirement (no plugin in the process: tests, command-line
// tools). An unknown LUID with the plugin present is not a free choice:
// *known is false and selection fails.
bool engine_adapter_luid(uint8_t luid_out[VK_LUID_SIZE], bool *known) {
#if defined(_WIN32)
    HMODULE plugin = GetModuleHandleW(L"ceyx_plugin.dll");
    if (plugin == nullptr) return false;
    using LuidFunction = bool (*)(uint8_t *);
    auto read_luid = reinterpret_cast<LuidFunction>(
        reinterpret_cast<void (*)()>(GetProcAddress(plugin, "CeyxDisplayEngineAdapterLuid")));
    *known = read_luid != nullptr && read_luid(luid_out);
    if (!*known) {
        std::fprintf(stderr,
                     "ceyx gpu: expected ceyx_plugin.dll to report the engine's adapter LUID "
                     "(CeyxDisplayEngineAdapterLuid), got %s; no Vulkan device is selected\n",
                     read_luid == nullptr ? "no such export" : "no LUID");
        std::fflush(stderr);
    }
    return true;
#else
    (void)luid_out;
    (void)known;
    return false;
#endif
}

void format_luid(const uint8_t luid[VK_LUID_SIZE], char text[2 * VK_LUID_SIZE + 1]) {
    for (int index = 0; index < VK_LUID_SIZE; ++index) {
        std::snprintf(text + 2 * index, 3, "%02x", luid[index]);
    }
}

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
    // LUID per device; valid only where the driver reports one.
    std::vector<std::vector<uint8_t>> device_luids(physical_devices.size());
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
            if (id_properties.deviceLUIDValid) {
                device_luids[index].assign(id_properties.deviceLUID,
                                           id_properties.deviceLUID + VK_LUID_SIZE);
            }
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
        record.device_max_binding_bytes = properties.limits.maxStorageBufferRange;
        record.binding_offset_alignment_bytes =
            properties.limits.minStorageBufferOffsetAlignment;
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
    // A device not on the engine's adapter is not selectable.
    uint8_t required_luid[VK_LUID_SIZE] = {};
    bool required_luid_known = false;
    const bool engine_adapter_required = engine_adapter_luid(required_luid, &required_luid_known);
    if (engine_adapter_required) {
        if (!required_luid_known) return false;
        for (size_t index = 0; index < candidates.size(); ++index) {
            const std::vector<uint8_t> &luid = device_luids[index];
            if (luid.empty() || std::memcmp(luid.data(), required_luid, VK_LUID_SIZE) != 0) {
                candidates[index].has_compute = false;
            }
        }
    }
    const int selected = ceyx::select_gpu_device(
        candidates.data(), static_cast<int>(candidates.size()), preference);
    if (selected < 0) {
        if (engine_adapter_required) {
            char expected[2 * VK_LUID_SIZE + 1];
            format_luid(required_luid, expected);
            std::fprintf(stderr,
                         "ceyx gpu: GPU device mismatch: expected a Vulkan compute device on the "
                         "display engine's adapter LUID %s, actual devices:",
                         expected);
            for (size_t index = 0; index < devices.size(); ++index) {
                char actual[2 * VK_LUID_SIZE + 1] = "none";
                if (!device_luids[index].empty()) format_luid(device_luids[index].data(), actual);
                std::fprintf(stderr, " [%s LUID %s]", devices[index].record.device_name, actual);
            }
            std::fprintf(stderr, "; no Vulkan device is selected\n");
            std::fflush(stderr);
        }
        return false;
    }
    ceyx::GpuCapabilityRecord record = devices[static_cast<size_t>(selected)].record;
    // Exact pick by deviceUUID (the Halide runtime fork's entry; a type string
    // cannot separate integrated from discrete in Halide v22.1.0's matcher, and an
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

}  // namespace

namespace ceyx {

bool query_vulkan_device_local_memory(uint64_t *usage_sum) {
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
            uint64_t usage = 0;
            for (uint32_t heap_index = 0; heap_index < memory.memoryProperties.memoryHeapCount;
                 ++heap_index) {
                const VkMemoryHeap &heap = memory.memoryProperties.memoryHeaps[heap_index];
                if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) continue;
                usage += budget.heapUsage[heap_index];
                answered = true;
            }
            if (answered) *usage_sum = usage;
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

}  // namespace ceyx

// Called by the Halide Vulkan runtime fork before its first context creation
// (halide_runtime_fork/vulkan.cpp note 12). True = a device is selected and
// its UUID and memory model are set.
extern "C" CEYX_FFI_EXPORT bool ceyx_vulkan_select_device() {
    return ceyx::select_vulkan_device_once();
}
#endif
