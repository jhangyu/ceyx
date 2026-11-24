#ifndef HALIDE_RUNTIME_VULKAN_CONTEXT_H
#define HALIDE_RUNTIME_VULKAN_CONTEXT_H

// =============================================================================
// [CEYX-FORK] Forked copy of Halide v22.1.0 src/runtime/vulkan_context.h
// Pristine copy: ./upstream/vulkan_context.h (diff against it for the delta).
// Changes (all tagged [CEYX-FORK]):
//   1. Decode lanes. A lane is the GPU submission state one Halide call uses
//      for its whole duration: a queue (shared round-robin when the device
//      has fewer queues than lanes), a fence, and a lane index that selects
//      the per-lane descriptor / pipeline / argument-buffer state of every
//      kernel entry point (vulkan_resources.h). VulkanContext takes a free
//      lane on construction and returns it on destruction; when every lane
//      is busy it waits for one. One lane is held by one call at a time, so
//      lane state needs no lock.
//   2. vk_create_device requests up to vulkan_maximum_lane_count queues from
//      the chosen compute family (upstream: one).
//   3. vk_submit_and_wait: submit on the lane queue (a short per-queue lock,
//      VkQueue is externally synchronized), then wait on the lane fence.
//      This replaces every vkQueueWaitIdle: a call waits for its own work
//      only, and each call stays blocking.
//   4. vk_destroy_context destroys the lane fences before the device and no
//      longer calls vkQueueWaitIdle (vkDeviceWaitIdle already covers every
//      queue).
//   5. Include order: vulkan_internal.h before vulkan_extensions.h, so this
//      directory's vulkan_internal.h wins the include guard (see vulkan.cpp).
//   6. vk_destroy_context destroys the debug messenger before the memory
//      allocator whose callbacks it reads (upstream order is a use-after-free).
//   7. vk_select_device_for_context honours halide_vulkan_set_device_uuid
//      (vulkan_extensions.h): that exact device, or no context.
//   8. vk_create_context destroys and clears the instance when device
//      selection or device creation fails, so a later acquire retries
//      instead of returning a context without a device (upstream crash).
//   9. Completion check. A driver may cut a submission it judges too long
//      (the Adreno kernel driver stops a dispatch at 2 s) and still signal the
//      fence, leaving partial output; the device loss only surfaces at the
//      next submit. Every submit therefore ends with the lane's completion
//      command buffer, which sets the lane's completion event after all
//      earlier work on the queue; vk_submit_and_wait fails the call when the
//      fence signals but the event is not set.
//  10. Device loss is sticky (gpu_capability.h DEVICE LOSS). After a GPU
//      reset a driver may report later submits, fences and events as
//      successful without running the work (the spec allows VK_SUCCESS from a
//      wait on a lost device), so the completion check of note 9 passes over
//      an unwritten buffer. vk_submit_and_wait marks the loss on any
//      VK_ERROR_DEVICE_LOST and fails with halide_error_code_device_run_failed
//      before the submit and after the wait while the loss is marked, so no
//      call returns success once any call has seen the loss.
//  11. One locked queue entry. VkQueue is externally synchronized (Vulkan spec,
//      vkQueueSubmit "Host Synchronization": host access to queue must be
//      externally synchronized). vk_queue_submit_locked is the only
//      vkQueueSubmit of the process: it takes the queue's lock from
//      vulkan_queue_submit_locks. The display surface submits through it
//      too (ceyx_vulkan_queue_submit, vulkan.cpp), on the cached queue, which
//      is lane queue 0. vkDeviceWaitIdle (also external sync of every queue)
//      holds every queue lock.
// =============================================================================

#include "printer.h"
#include "runtime_internal.h"
#include "scoped_mutex_lock.h"
#include "scoped_spin_lock.h"

#include "vulkan_internal.h"  // [CEYX-FORK] must precede vulkan_extensions.h (note 5)
#include "vulkan_extensions.h"
#include "vulkan_memory.h"

// [CEYX-FORK] note 10. Ceyx's process device-loss state (src/pipeline/gpu_capability.cpp).
extern "C" void ceyx_gpu_device_mark_lost(const char *source);
extern "C" bool ceyx_gpu_device_is_lost();

// --------------------------------------------------------------------------

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {

// --------------------------------------------------------------------------

// Vulkan Memory allocator for host-device allocations
halide_vulkan_memory_allocator *WEAK cached_allocator = nullptr;

// Cached instance related handles for device resources
VkInstance WEAK cached_instance = VK_NULL_HANDLE;
VkDevice WEAK cached_device = VK_NULL_HANDLE;
VkQueue WEAK cached_queue = VK_NULL_HANDLE;
VkPhysicalDevice WEAK cached_physical_device = VK_NULL_HANDLE;
uint32_t WEAK cached_queue_family_index = 0;
VkDebugUtilsMessengerEXT WEAK cached_messenger = VK_NULL_HANDLE;

// A Vulkan context/queue/synchronization lock defined in this module with weak linkage
// [CEYX-FORK] Guards context creation and destruction only; it is never held
// while GPU work runs.
WEAK halide_mutex thread_lock;

// --------------------------------------------------------------------------
// [CEYX-FORK] Decode lanes (header note 1).
// --------------------------------------------------------------------------

// ponytail: fixed lane table. A Halide call beyond this many concurrent calls
// waits for a free lane (correct, just serialized). 16 = the decode slot
// ceiling of the host library; raise it together with that ceiling.
constexpr uint32_t vulkan_maximum_lane_count = 16;

struct VulkanLane {
    uint32_t index;
    bool in_use;
    VkFence fence;
    // Completion check (header note 9): set by completion_command_buffer,
    // which completion_pool owns.
    VkEvent completion_event;
    VkCommandPool completion_pool;
    VkCommandBuffer completion_command_buffer;
};

WEAK VulkanLane vulkan_lanes[vulkan_maximum_lane_count];
WEAK halide_mutex vulkan_lane_lock;
WEAK halide_cond vulkan_lane_available;

// Queues of the chosen compute family; lane i submits to queue (i % count).
WEAK VkQueue vulkan_queues[vulkan_maximum_lane_count];
WEAK uint32_t vulkan_queue_count = 0;
WEAK halide_mutex vulkan_queue_submit_locks[vulkan_maximum_lane_count];

namespace {

// [CEYX-FORK] note 11. Submits under the lock of the lane queue `queue` is.
// A queue that is not a lane queue is refused (VK_ERROR_INITIALIZATION_FAILED): every
// submitter must share the lanes' lock.
VkResult vk_queue_submit_locked(void *user_context, VkQueue queue, uint32_t submit_count,
                                const VkSubmitInfo *submits, VkFence fence) {
    for (uint32_t n = 0; n < vulkan_queue_count; ++n) {
        if (vulkan_queues[n] == queue) {
            ScopedMutexLock lock(&vulkan_queue_submit_locks[n]);
            return vkQueueSubmit(queue, submit_count, submits, fence);
        }
    }
    error(user_context) << "Vulkan: submit refused: queue " << (void *)queue << " is not one of the "
                        << vulkan_queue_count << " lane queues (expected a queue from the Halide context)\n";
    return VK_ERROR_INITIALIZATION_FAILED;
}

void vk_release_lane(VulkanLane *lane) {
    ScopedMutexLock lock(&vulkan_lane_lock);
    lane->in_use = false;
    halide_cond_signal(&vulkan_lane_available);
}

// Creates the lane's completion event and the command buffer that sets it
// after all earlier work on the queue (header note 9). The command buffer is
// recorded once and resubmitted: a lane runs one submit at a time and waits
// for it. Handles created before a failure stay in the lane for
// vk_destroy_lanes.
bool vk_create_lane_completion_check(void *user_context, VulkanMemoryAllocator *allocator,
                                     uint32_t queue_family_index, VulkanLane *lane) {
    VkDevice device = allocator->current_device();
    VkEventCreateInfo event_info = {
        VK_STRUCTURE_TYPE_EVENT_CREATE_INFO,  // struct type
        nullptr,                              // pointer to struct extending this
        0                                     // flags
    };
    VkResult result = vkCreateEvent(device, &event_info, allocator->callbacks(), &(lane->completion_event));
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkCreateEvent returned " << vk_get_error_name(result) << "\n";
        lane->completion_event = VK_NULL_HANDLE;
        return false;
    }
    VkCommandPoolCreateInfo pool_info = {
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,  // struct type
        nullptr,                                     // pointer to struct extending this
        0,                                           // flags: one buffer, recorded once
        queue_family_index                           // the compute family every lane queue belongs to
    };
    result = vkCreateCommandPool(device, &pool_info, allocator->callbacks(), &(lane->completion_pool));
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkCreateCommandPool returned " << vk_get_error_name(result) << "\n";
        lane->completion_pool = VK_NULL_HANDLE;
        return false;
    }
    VkCommandBufferAllocateInfo buffer_info = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,  // struct type
        nullptr,                                         // pointer to struct extending this
        lane->completion_pool,                           // command pool for allocation
        VK_COMMAND_BUFFER_LEVEL_PRIMARY,                 // command buffer level
        1                                                // number to allocate
    };
    result = vkAllocateCommandBuffers(device, &buffer_info, &(lane->completion_command_buffer));
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkAllocateCommandBuffers returned " << vk_get_error_name(result) << "\n";
        lane->completion_command_buffer = VK_NULL_HANDLE;
        return false;
    }
    VkCommandBufferBeginInfo begin_info = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,  // struct type
        nullptr,                                      // pointer to struct extending this
        0,                                            // flags: resubmitted, never simultaneously
        nullptr                                       // inheritance info (primary buffer)
    };
    result = vkBeginCommandBuffer(lane->completion_command_buffer, &begin_info);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkBeginCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return false;
    }
    vkCmdSetEvent(lane->completion_command_buffer, lane->completion_event, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    result = vkEndCommandBuffer(lane->completion_command_buffer);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkEndCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return false;
    }
    return true;
}

// Takes a free lane, waiting while all are busy. Creates the lane fence and
// completion check on first use. Returns nullptr only if they cannot be
// created.
VulkanLane *vk_acquire_lane(void *user_context, VulkanMemoryAllocator *allocator, uint32_t queue_family_index) {
    VulkanLane *lane = nullptr;
    {
        ScopedMutexLock lock(&vulkan_lane_lock);
        while (lane == nullptr) {
            for (uint32_t i = 0; i < vulkan_maximum_lane_count; ++i) {
                if (!vulkan_lanes[i].in_use) {
                    lane = &vulkan_lanes[i];
                    lane->index = i;
                    lane->in_use = true;
                    break;
                }
            }
            if (lane == nullptr) {
                halide_cond_wait(&vulkan_lane_available, &vulkan_lane_lock);
            }
        }
    }
    if (lane->fence == VK_NULL_HANDLE) {
        VkFenceCreateInfo fence_info = {
            VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,  // struct type
            nullptr,                              // pointer to struct extending this
            0                                     // flags: created unsignaled
        };
        VkResult result = vkCreateFence(allocator->current_device(), &fence_info, allocator->callbacks(), &(lane->fence));
        if (result != VK_SUCCESS) {
            error(user_context) << "Vulkan: vkCreateFence returned " << vk_get_error_name(result) << "\n";
            lane->fence = VK_NULL_HANDLE;
            vk_release_lane(lane);
            return nullptr;
        }
    }
    if (lane->completion_command_buffer == VK_NULL_HANDLE &&
        !vk_create_lane_completion_check(user_context, allocator, queue_family_index, lane)) {
        vk_release_lane(lane);
        return nullptr;
    }
    return lane;
}

// Destroys every lane fence and completion check. Caller holds thread_lock
// and guarantees no call is in flight (device release contract).
void vk_destroy_lanes(void *user_context, VkDevice device, const VkAllocationCallbacks *alloc_callbacks) {
    ScopedMutexLock lock(&vulkan_lane_lock);
    for (uint32_t i = 0; i < vulkan_maximum_lane_count; ++i) {
        if (vulkan_lanes[i].fence != VK_NULL_HANDLE) {
            vkDestroyFence(device, vulkan_lanes[i].fence, alloc_callbacks);
            vulkan_lanes[i].fence = VK_NULL_HANDLE;
        }
        if (vulkan_lanes[i].completion_pool != VK_NULL_HANDLE) {
            // Destroying the pool frees its command buffer.
            vkDestroyCommandPool(device, vulkan_lanes[i].completion_pool, alloc_callbacks);
            vulkan_lanes[i].completion_pool = VK_NULL_HANDLE;
            vulkan_lanes[i].completion_command_buffer = VK_NULL_HANDLE;
        }
        if (vulkan_lanes[i].completion_event != VK_NULL_HANDLE) {
            vkDestroyEvent(device, vulkan_lanes[i].completion_event, alloc_callbacks);
            vulkan_lanes[i].completion_event = VK_NULL_HANDLE;
        }
        vulkan_lanes[i].in_use = false;
    }
    for (uint32_t i = 0; i < vulkan_maximum_lane_count; ++i) {
        vulkan_queues[i] = VK_NULL_HANDLE;
    }
    vulkan_queue_count = 0;
}

}  // namespace

// --------------------------------------------------------------------------

// Helper object to acquire and release the Vulkan context.
class VulkanContext {
    void *user_context;

public:
    VulkanMemoryAllocator *allocator = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family_index = 0;  // used for operations requiring queue family
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    halide_error_code_t error = halide_error_code_success;
    VulkanLane *lane = nullptr;  // [CEYX-FORK] held for this object's lifetime (note 1)

    HALIDE_ALWAYS_INLINE explicit VulkanContext(void *user_context)
        : user_context(user_context) {

        int result = halide_vulkan_acquire_context(user_context,
                                                   reinterpret_cast<halide_vulkan_memory_allocator **>(&allocator),
                                                   &instance, &device, &physical_device, &queue, &queue_family_index, &messenger);
        if (result != halide_error_code_success) {
            error = halide_error_code_device_interface_no_device;
            halide_error_no_device_interface(user_context);
        }
        // [CEYX-FORK] Bind this call to a lane and use the lane's queue.
        if ((error == halide_error_code_success) && (allocator != nullptr) && (vulkan_queue_count > 0)) {
            lane = vk_acquire_lane(user_context, allocator, queue_family_index);
            if (lane == nullptr) {
                error = halide_error_code_generic_error;
            } else {
                queue = vulkan_queues[lane->index % vulkan_queue_count];
            }
        }
        halide_debug_assert(user_context, allocator != nullptr);
        halide_debug_assert(user_context, instance != VK_NULL_HANDLE);
        halide_debug_assert(user_context, device != VK_NULL_HANDLE);
        halide_debug_assert(user_context, queue != VK_NULL_HANDLE);
        halide_debug_assert(user_context, physical_device != VK_NULL_HANDLE);
    }

    HALIDE_ALWAYS_INLINE ~VulkanContext() {
        if (lane != nullptr) {
            vk_release_lane(lane);  // [CEYX-FORK]
        }
        halide_vulkan_release_context(user_context, instance, device, queue, messenger);
    }

    // For now, this is always nullptr
    HALIDE_ALWAYS_INLINE const VkAllocationCallbacks *allocation_callbacks() {
        return nullptr;
    }
};

// --------------------------------------------------------------------------

namespace {

// [CEYX-FORK] Submit one recorded command buffer on the caller's lane and
// wait for exactly that work (header note 3), then check that it ran to its
// end (header note 9).
int vk_submit_and_wait(void *user_context, VulkanContext &ctx, VkCommandBuffer command_buffer, const char *work_name) {
    if (ctx.lane == nullptr) {
        error(user_context) << "Vulkan: Unable to submit ... no decode lane bound to the context!\n";
        return halide_error_code_internal_error;
    }
    if (ceyx_gpu_device_is_lost()) {
        error(user_context) << "Vulkan: " << work_name << " not submitted: the device was lost earlier"
                            << " (VK_ERROR_DEVICE_LOST); no GPU work runs until the process restarts\n";
        return halide_error_code_device_run_failed;
    }

    // The completion event is reset here and set by the second buffer once all
    // earlier work on the queue has completed.
    VkResult result = vkResetEvent(ctx.device, ctx.lane->completion_event);
    if (result == VK_ERROR_DEVICE_LOST) {
        ceyx_gpu_device_mark_lost("vulkan:vkResetEvent");
    }
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkResetEvent returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }
    VkCommandBuffer command_buffers[2] = {command_buffer, ctx.lane->completion_command_buffer};
    VkSubmitInfo submit_info =
        {
            VK_STRUCTURE_TYPE_SUBMIT_INFO,  // struct type
            nullptr,                        // pointer to struct extending this
            0,                              // wait semaphore count
            nullptr,                        // semaphores
            nullptr,                        // pipeline stages where semaphore waits occur
            2,                              // how many command buffers to execute
            command_buffers,                // the command buffers
            0,                              // number of semaphores to signal
            nullptr                         // the semaphores to signal
        };

    result = vk_queue_submit_locked(user_context, ctx.queue, 1, &submit_info, ctx.lane->fence);
    if (result == VK_ERROR_DEVICE_LOST) {
        ceyx_gpu_device_mark_lost("vulkan:vkQueueSubmit");
    }
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkQueueSubmit returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }

    result = vkWaitForFences(ctx.device, 1, &(ctx.lane->fence), VK_TRUE, (uint64_t)(-1));
    VkResult reset_result = vkResetFences(ctx.device, 1, &(ctx.lane->fence));
    if (result == VK_ERROR_DEVICE_LOST) {
        ceyx_gpu_device_mark_lost("vulkan:vkWaitForFences");
    }
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkWaitForFences returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }
    if (reset_result == VK_ERROR_DEVICE_LOST) {
        ceyx_gpu_device_mark_lost("vulkan:vkResetFences");
    }
    if (reset_result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkResetFences returned " << vk_get_error_name(reset_result) << "\n";
        return halide_error_code_generic_error;
    }
    const VkResult completion = vkGetEventStatus(ctx.device, ctx.lane->completion_event);
    if (completion == VK_ERROR_DEVICE_LOST) {
        ceyx_gpu_device_mark_lost("vulkan:vkGetEventStatus");
    }
    if (completion != VK_EVENT_SET) {
        error(user_context) << "Vulkan: " << work_name << " did not run to completion: the fence signalled but the "
                            << "completion event is " << vk_get_error_name(completion)
                            << " (expected VK_EVENT_SET); the driver stopped the work, its output is invalid\n";
        return halide_error_code_device_run_failed;
    }
    // Another lane may have seen the loss while this one waited (note 10).
    if (ceyx_gpu_device_is_lost()) {
        error(user_context) << "Vulkan: " << work_name << " reported completion on a lost device"
                            << " (VK_ERROR_DEVICE_LOST); its output is invalid\n";
        return halide_error_code_device_run_failed;
    }
    return halide_error_code_success;
}

int vk_find_compute_capability(void *user_context, int *major, int *minor) {
    debug(user_context) << " vk_find_compute_capability (user_context: " << user_context << ")\n";

    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    uint32_t queue_family_index = 0;

    if (!lib_vulkan) {
        // If the Vulkan loader can't be found, we want to return compute
        // capability of (0, 0) ... this is not considered an error. So we
        // should be very careful about looking for Vulkan without tripping
        // any errors in the rest of this runtime.
        void *sym = halide_vulkan_get_symbol(user_context, "vkCreateInstance");
        if (!sym) {
            *major = *minor = 0;
            return halide_error_code_success;
        }
    }

    if (vkCreateInstance == nullptr) {
        vk_load_vulkan_loader_functions(user_context);
        if (vkCreateInstance == nullptr) {
            debug(user_context) << "  no valid vulkan loader library was found ...\n";
            *major = *minor = 0;
            return halide_error_code_success;
        }
    }

    StringTable requested_layers;
    vk_get_requested_layers(user_context, requested_layers);

    // Attempt to find a suitable instance that can support the requested layers
    const VkAllocationCallbacks *alloc_callbacks = halide_vulkan_get_allocation_callbacks(user_context);
    int status = vk_create_instance(user_context, requested_layers, &instance, alloc_callbacks);
    if (status != halide_error_code_success) {
        debug(user_context) << "  no valid vulkan runtime was found ...\n";
        *major = *minor = 0;
        return 0;
    }

    status = vk_select_device_for_context(user_context, &instance, &device, &physical_device, &queue_family_index);
    if (status != halide_error_code_success) {
        debug(user_context) << "  no valid vulkan device was found ...\n";
        *major = *minor = 0;
        return 0;
    }

    VkPhysicalDeviceProperties device_properties = {0};
    debug(user_context) << "  querying for device properties ...\n";
    vkGetPhysicalDeviceProperties(physical_device, &device_properties);
    *major = VK_API_VERSION_MAJOR(device_properties.apiVersion);
    *minor = VK_API_VERSION_MINOR(device_properties.apiVersion);
    debug(user_context) << "  found device compute capability v" << *major << "." << *minor << " ...\n";

    vk_destroy_instance(user_context, instance, alloc_callbacks);
    return 0;
}

// Initializes the instance (used by the default vk_create_context)
int vk_create_instance(void *user_context, const StringTable &requested_layers, VkInstance *instance, const VkAllocationCallbacks *alloc_callbacks) {
    debug(user_context) << " vk_create_instance (user_context: " << user_context << ")\n";

    StringTable required_instance_extensions;
    vk_get_required_instance_extensions(user_context, required_instance_extensions);

    StringTable optional_instance_extensions;
    vk_get_optional_instance_extensions(user_context, optional_instance_extensions);

    StringTable supported_instance_extensions;
    vk_get_supported_instance_extensions(user_context, supported_instance_extensions);

    bool valid_instance = vk_validate_required_extension_support(user_context, required_instance_extensions, supported_instance_extensions);
    halide_abort_if_false(user_context, valid_instance);

    debug(user_context) << "  found " << (uint32_t)required_instance_extensions.size() << " required extensions for instance!\n";
    for (int n = 0; n < (int)required_instance_extensions.size(); ++n) {
        debug(user_context) << "  extension: " << required_instance_extensions[n] << "\n";
    }

    // enable all available optional extensions
    debug(user_context) << "  checking for " << (uint32_t)optional_instance_extensions.size() << " optional extensions for instance ...\n";
    for (uint32_t n = 0; n < optional_instance_extensions.size(); ++n) {
        if (supported_instance_extensions.contains(optional_instance_extensions[n])) {
            debug(user_context) << "   optional extension: " << optional_instance_extensions[n] << "\n";
            required_instance_extensions.append(user_context, optional_instance_extensions[n]);
        }
    }

    // If we're running under Molten VK, we must enable the portability extension and create flags
    // to allow non-physical devices that are emulated to appear in the device list.
    uint32_t create_flags = 0;
    if (supported_instance_extensions.contains("VK_KHR_portability_enumeration") &&
        supported_instance_extensions.contains("VK_MVK_macos_surface")) {
        create_flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        required_instance_extensions.append(user_context, "VK_KHR_portability_enumeration");
    }

    VkApplicationInfo app_info = {
        VK_STRUCTURE_TYPE_APPLICATION_INFO,                                                        // struct type
        nullptr,                                                                                   // Next
        "Runtime",                                                                                 // application name
        VK_MAKE_API_VERSION(0, 1, 0, 0),                                                           // app version
        "Halide",                                                                                  // engine name
        VK_MAKE_API_VERSION(0, HALIDE_VERSION_MAJOR, HALIDE_VERSION_MINOR, HALIDE_VERSION_PATCH),  // engine version
        VK_API_VERSION_1_3};                                                                       // FIXME: only use the minimum capability necessary

    VkInstanceCreateInfo create_info = {
        VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        nullptr,                                                                            // Next
        create_flags,                                                                       // Flags
        &app_info,                                                                          // ApplicationInfo
        (uint32_t)requested_layers.size(), requested_layers.data(),                         // Layers
        (uint32_t)required_instance_extensions.size(), required_instance_extensions.data()  // Extensions
    };

    VkResult result = vkCreateInstance(&create_info, alloc_callbacks, instance);
    if (result != VK_SUCCESS) {
        debug(user_context) << "Vulkan: vkCreateInstance failed with return code: " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_interface_no_device;
    }

    vk_load_vulkan_instance_functions(user_context, *instance);
    if (vkCreateDevice == nullptr) {
        error(user_context) << "Vulkan: Failed to resolve instance API methods to create device!\n";
        return halide_error_code_symbol_not_found;
    }

    return halide_error_code_success;
}

int vk_destroy_instance(void *user_context, VkInstance instance, const VkAllocationCallbacks *alloc_callbacks) {
    debug(user_context) << " vk_destroy_instance (user_context: " << user_context << ", device: " << (void *)instance << ", alloc_callbacks: " << (void *)alloc_callbacks << ")\n";
    vkDestroyInstance(instance, alloc_callbacks);
    vk_unload_vulkan_instance_functions(user_context);
    return halide_error_code_success;
}

int vk_select_device_for_context(void *user_context,
                                 VkInstance *instance, VkDevice *device,
                                 VkPhysicalDevice *physical_device,
                                 uint32_t *queue_family_index) {
    // query for the number of physical devices available in this instance
    uint32_t device_count = 0;
    VkResult result = vkEnumeratePhysicalDevices(*instance, &device_count, nullptr);
    if ((result != VK_SUCCESS) && (result != VK_INCOMPLETE)) {
        debug(user_context) << "Vulkan: vkEnumeratePhysicalDevices failed with return code: " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_interface_no_device;
    }
    if (device_count == 0) {
        debug(user_context) << "Vulkan: No devices found.\n";
        return halide_error_code_device_interface_no_device;
    }

    // allocate enough storage for the physical device query results
    BlockStorage::Config device_query_storage_config;
    device_query_storage_config.entry_size = sizeof(VkPhysicalDevice);
    BlockStorage device_query_storage(user_context, device_query_storage_config);
    device_query_storage.resize(user_context, device_count);

    VkPhysicalDevice chosen_device = VK_NULL_HANDLE;
    VkPhysicalDevice *avail_devices = (VkPhysicalDevice *)(device_query_storage.data());
    if (avail_devices == nullptr) {
        debug(user_context) << "Vulkan: Out of system memory!\n";
        return halide_error_code_out_of_memory;
    }
    result = vkEnumeratePhysicalDevices(*instance, &device_count, avail_devices);
    if ((result != VK_SUCCESS) && (result != VK_INCOMPLETE)) {
        debug(user_context) << "Vulkan: vkEnumeratePhysicalDevices failed with return code: " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_interface_no_device;
    }

    // [CEYX-FORK] Explicit device UUID (halide_vulkan_set_device_uuid): take
    // exactly that device, or fail; never fall back to another device (note 7).
    uint8_t requested_uuid[VK_UUID_SIZE];
    if (halide_vulkan_get_device_uuid(requested_uuid)) {
        if (vkGetPhysicalDeviceProperties2 == nullptr) {
            error(user_context) << "Vulkan: Device UUID requested but vkGetPhysicalDeviceProperties2 is unavailable!\n";
            return halide_error_code_device_interface_no_device;
        }
        VkPhysicalDevice matched_device = VK_NULL_HANDLE;
        for (uint32_t i = 0; (matched_device == VK_NULL_HANDLE) && (i < device_count); i++) {
            VkPhysicalDeviceIDProperties id_properties = {};
            id_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 properties2 = {};
            properties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            properties2.pNext = &id_properties;
            vkGetPhysicalDeviceProperties2(avail_devices[i], &properties2);
            if (memcmp(id_properties.deviceUUID, requested_uuid, VK_UUID_SIZE) == 0) {
                matched_device = avail_devices[i];
            }
        }
        if (matched_device == VK_NULL_HANDLE) {
            error(user_context) << "Vulkan: No device has the requested device UUID!\n";
            return halide_error_code_device_interface_no_device;
        }
        uint32_t family_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(matched_device, &family_count, nullptr);
        BlockStorage::Config family_storage_config;
        family_storage_config.entry_size = sizeof(VkQueueFamilyProperties);
        BlockStorage family_storage(user_context, family_storage_config);
        family_storage.resize(user_context, family_count);
        VkQueueFamilyProperties *families = (VkQueueFamilyProperties *)(family_storage.data());
        if (families != nullptr) {
            vkGetPhysicalDeviceQueueFamilyProperties(matched_device, &family_count, families);
            for (uint32_t j = 0; j < family_count; j++) {
                if ((families[j].queueCount > 0) && (families[j].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
                    *queue_family_index = j;
                    *physical_device = matched_device;
                    return halide_error_code_success;
                }
            }
        }
        error(user_context) << "Vulkan: The device with the requested UUID has no compute queue!\n";
        return halide_error_code_device_interface_no_device;
    }

    // get the configurable device type to search for (e.g. 'cpu', 'gpu', 'integrated-gpu', 'discrete-gpu', ...)
    const char *dev_type = halide_vulkan_get_device_type(user_context);

    // try to find a matching device that supports compute.
    uint32_t queue_family = 0;
    for (uint32_t i = 0; (chosen_device == VK_NULL_HANDLE) && (i < device_count); i++) {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(avail_devices[i], &properties);
        debug(user_context) << "Vulkan: Checking device #" << i << "='" << properties.deviceName << "'\n";

        int matching_device = 0;
        if ((dev_type != nullptr) && (*dev_type != '\0')) {
            if (strstr(dev_type, "cpu") && (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)) {
                matching_device = 1;
            } else if (strstr(dev_type, "integrated-gpu") && ((properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU))) {
                matching_device = 1;
            } else if (strstr(dev_type, "discrete-gpu") && ((properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU))) {
                matching_device = 1;
            } else if (strstr(dev_type, "virtual-gpu") && (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU)) {
                matching_device = 1;
            } else if (strstr(dev_type, "gpu") && ((properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) || (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU))) {
                matching_device = 1;
            }
        } else {
            // use a non-virtual gpu device by default
            if ((properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ||
                (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) {
                matching_device = 1;
            }
        }

        if (matching_device) {
            // get the number of supported queues for this physical device
            uint32_t queue_properties_count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(avail_devices[i], &queue_properties_count, nullptr);
            if (queue_properties_count < 1) {
                continue;
            }

            // allocate enough storage for the queue properties query results
            BlockStorage::Config queue_properties_storage_config;
            queue_properties_storage_config.entry_size = sizeof(VkPhysicalDevice);
            BlockStorage queue_properties_storage(user_context, queue_properties_storage_config);
            queue_properties_storage.resize(user_context, queue_properties_count);

            VkQueueFamilyProperties *queue_properties = (VkQueueFamilyProperties *)(queue_properties_storage.data());
            vkGetPhysicalDeviceQueueFamilyProperties(avail_devices[i], &queue_properties_count, queue_properties);
            for (uint32_t j = 0; (chosen_device == nullptr) && (j < queue_properties_count); j++) {
                if (queue_properties[j].queueCount > 0 &&
                    queue_properties[j].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                    chosen_device = avail_devices[i];
                    queue_family = j;

                    debug(user_context) << "Vulkan: Found matching compute device '" << properties.deviceName << "'\n";
                }
            }
        }
    }
    // If nothing, just try the first one for now.
    if (chosen_device == nullptr) {
        queue_family = 0;
        chosen_device = avail_devices[0];
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(chosen_device, &properties);
        debug(user_context) << "Vulkan: Defaulting to first compute device '" << properties.deviceName << "'\n";
    }

    *queue_family_index = queue_family;
    *physical_device = chosen_device;
    return halide_error_code_success;
}

int vk_create_device(void *user_context, const StringTable &requested_layers, VkInstance *instance, VkDevice *device, VkQueue *queue,
                     VkPhysicalDevice *physical_device, uint32_t *queue_family_index, const VkAllocationCallbacks *alloc_callbacks) {
    debug(user_context) << " vk_create_device (user_context=" << user_context << ")\n";

    // Get the API version to determine what device features are valid to search for
    VkPhysicalDeviceProperties device_properties = {0};
    debug(user_context) << "  querying for device properties ...\n";
    vkGetPhysicalDeviceProperties(*physical_device, &device_properties);
    uint32_t major_version = VK_API_VERSION_MAJOR(device_properties.apiVersion);
    uint32_t minor_version = VK_API_VERSION_MINOR(device_properties.apiVersion);
    bool has_capability_v11 = (major_version >= 1) && (minor_version >= 1);  // supports >= v1.1
    bool has_capability_v12 = (major_version >= 1) && (minor_version >= 2);  // supports >= v1.2
    debug(user_context) << "  found device compute capability v" << major_version << "." << minor_version << " ...\n";

    debug(user_context) << "  checking for required device extensions ...\n";
    StringTable required_device_extensions;
    vk_get_required_device_extensions(user_context, major_version, minor_version, required_device_extensions);

    debug(user_context) << "  checking for optional device extensions ...\n";
    StringTable optional_device_extensions;
    vk_get_optional_device_extensions(user_context, major_version, minor_version, optional_device_extensions);

    debug(user_context) << "  validating supported device extensions ...\n";
    StringTable supported_device_extensions;
    vk_get_supported_device_extensions(user_context, *physical_device, supported_device_extensions);

    bool valid_device = vk_validate_required_extension_support(user_context, required_device_extensions, supported_device_extensions);
    if (!valid_device) {
        debug(user_context) << "Vulkan: Unable to validate required extension support!\n";
        return halide_error_code_device_interface_no_device;
    }

    debug(user_context) << "  found " << (uint32_t)required_device_extensions.size() << " required extensions for device!\n";
    for (uint32_t n = 0; n < required_device_extensions.size(); ++n) {
        debug(user_context) << "   required extension: " << required_device_extensions[n] << "\n";
    }

    // enable all available optional extensions
    debug(user_context) << "  checking for " << (uint32_t)optional_device_extensions.size() << " optional extensions for device ...\n";
    for (uint32_t n = 0; n < optional_device_extensions.size(); ++n) {
        if (supported_device_extensions.contains(optional_device_extensions[n])) {
            debug(user_context) << "   optional extension: " << optional_device_extensions[n] << "\n";
            required_device_extensions.append(user_context, optional_device_extensions[n]);
        }
    }

    // [CEYX-FORK] One queue per decode lane, up to what the family offers (note 2).
    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(*physical_device, &family_count, nullptr);
    uint32_t lane_queue_count = 1;
    if (*queue_family_index < family_count) {
        BlockStorage::Config family_storage_config;
        family_storage_config.entry_size = sizeof(VkQueueFamilyProperties);
        BlockStorage family_storage(user_context, family_storage_config);
        family_storage.resize(user_context, family_count);
        VkQueueFamilyProperties *families = (VkQueueFamilyProperties *)(family_storage.data());
        if (families != nullptr) {
            vkGetPhysicalDeviceQueueFamilyProperties(*physical_device, &family_count, families);
            lane_queue_count = families[*queue_family_index].queueCount;
        }
    }
    if (lane_queue_count < 1) {
        lane_queue_count = 1;
    }
    if (lane_queue_count > vulkan_maximum_lane_count) {
        lane_queue_count = vulkan_maximum_lane_count;
    }
    float queue_priorities[vulkan_maximum_lane_count];
    for (uint32_t n = 0; n < vulkan_maximum_lane_count; ++n) {
        queue_priorities[n] = 1.0f;
    }
    VkDeviceQueueCreateInfo device_queue_create_info = {
        VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        nullptr,  // Next
        0,        // Flags
        *queue_family_index,
        lane_queue_count,
        queue_priorities,
    };

    // Get the device features so that all supported features are enabled when device is created
    VkPhysicalDeviceFeatures device_features = {};
    void *extended_features_ptr = nullptr;
    void *standard_features_ptr = nullptr;

    debug(user_context) << "  querying for device features...\n";
    vkGetPhysicalDeviceFeatures(*physical_device, &device_features);
    debug(user_context) << "   shader float64 support: " << (device_features.shaderFloat64 ? "true" : "false") << "...\n";
    debug(user_context) << "   shader int64 support: " << (device_features.shaderInt64 ? "true" : "false") << "...\n";
    debug(user_context) << "   shader int16 support: " << (device_features.shaderInt16 ? "true" : "false") << "...\n";

    // assemble the chain of features to query, but only add the ones that exist in the API version

    // note: requires v1.2+
    VkPhysicalDeviceShaderFloat16Int8FeaturesKHR shader_f16_i8_ext = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR,
                                                                      nullptr, VK_FALSE, VK_FALSE};

    // note: requires v1.2+
    VkPhysicalDevice8BitStorageFeaturesKHR storage_8bit_ext = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES_KHR,
                                                               &shader_f16_i8_ext, VK_FALSE, VK_FALSE, VK_FALSE};

    // note: requires v1.1+
    VkPhysicalDevice16BitStorageFeaturesKHR storage_16bit_ext = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES_KHR,
                                                                 (has_capability_v12 ? &storage_8bit_ext : nullptr),
                                                                 VK_FALSE, VK_FALSE, VK_FALSE, VK_FALSE};

    VkPhysicalDeviceFeatures2KHR device_features_ext = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2_KHR,
        &storage_16bit_ext, device_features};

    // Look for extended device feature query method (KHR was removed when it was adopted into v1.1+)
    PFN_vkGetPhysicalDeviceFeatures2KHR vkGetPhysicalDeviceFeatures2KHR = (PFN_vkGetPhysicalDeviceFeatures2KHR)vkGetInstanceProcAddr(*instance, "vkGetPhysicalDeviceFeatures2KHR");  // v1.0+
    if (!vkGetPhysicalDeviceFeatures2KHR) {
        vkGetPhysicalDeviceFeatures2KHR = (PFN_vkGetPhysicalDeviceFeatures2KHR)vkGetInstanceProcAddr(*instance, "vkGetPhysicalDeviceFeatures2");
    }

    // If the instance runtime supports querying extended device features, request them
    if (vkGetPhysicalDeviceFeatures2KHR && has_capability_v11) {

        debug(user_context) << "  querying for extended device features...\n";
        vkGetPhysicalDeviceFeatures2KHR(*physical_device, &device_features_ext);
        debug(user_context) << "   shader int8 support: " << (shader_f16_i8_ext.shaderInt8 ? "true" : "false") << "...\n";
        debug(user_context) << "   shader float16 support: " << (shader_f16_i8_ext.shaderFloat16 ? "true" : "false") << "...\n";
        if (has_capability_v12) {
            debug(user_context) << "   storage buffer 8bit access support: " << (storage_8bit_ext.storageBuffer8BitAccess ? "true" : "false") << "...\n";
            debug(user_context) << "   storage buffer 16bit access support: " << (storage_16bit_ext.storageBuffer16BitAccess ? "true" : "false") << "...\n";
        }
        extended_features_ptr = (void *)(&device_features_ext);  // pass extended features (which also contains the standard features)
    } else {
        standard_features_ptr = &device_features;  // pass v1.0 standard features
    }

    // [CEYX-FORK] Every AOT kernel is compiled with vk_int8/vk_int16/vk_int64/vk_float16 and the
    // strict-float pass declares RTE and SignedZeroInfNanPreserve, so a device that lacks one of
    // these must fail here, by name, instead of running modules with unenabled capabilities.
    // DenormPreserve is not required: the strict-float pass drops it when the device lacks it.
    VkPhysicalDeviceFloatControlsProperties float_controls_properties = {};
    float_controls_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES;
    if (vkGetPhysicalDeviceProperties2 == nullptr) {
        error(user_context) << "Vulkan: vkGetPhysicalDeviceProperties2 is unavailable; cannot read float controls of device '"
                            << device_properties.deviceName << "'\n";
        return halide_error_code_device_interface_no_device;
    }
    VkPhysicalDeviceProperties2 float_controls_query = {};
    float_controls_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    float_controls_query.pNext = &float_controls_properties;
    vkGetPhysicalDeviceProperties2(*physical_device, &float_controls_query);

    const VkPhysicalDeviceFeatures &queried_features = extended_features_ptr ? device_features_ext.features : device_features;
    struct RequiredDeviceFeature {
        const char *name;
        VkBool32 supported;
    };
    const RequiredDeviceFeature required_device_features[] = {
        {"shaderInt8", shader_f16_i8_ext.shaderInt8},
        {"shaderInt16", queried_features.shaderInt16},
        {"shaderInt64", queried_features.shaderInt64},
        {"shaderFloat16", shader_f16_i8_ext.shaderFloat16},
        {"storageBuffer8BitAccess", storage_8bit_ext.storageBuffer8BitAccess},
        {"storageBuffer16BitAccess", storage_16bit_ext.storageBuffer16BitAccess},
        {"shaderRoundingModeRTEFloat32", float_controls_properties.shaderRoundingModeRTEFloat32},
        {"shaderSignedZeroInfNanPreserveFloat32", float_controls_properties.shaderSignedZeroInfNanPreserveFloat32},
    };
    for (const RequiredDeviceFeature &feature : required_device_features) {
        if (feature.supported != VK_TRUE) {
            error(user_context) << "Vulkan: required device feature " << feature.name
                                << " expected true, actual false, on device '" << device_properties.deviceName
                                << "' (apiVersion " << major_version << "." << minor_version << ")\n";
            return halide_error_code_device_interface_no_device;
        }
    }

    VkDeviceCreateInfo device_create_info = {
        VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        extended_features_ptr,  // Extended struct ptr (used here for requesting chain of extended features)
        0,                      // Flags
        1,                      // Count of queues to create
        &device_queue_create_info,
        (uint32_t)requested_layers.size(), requested_layers.data(),                      // Layers
        (uint32_t)required_device_extensions.size(), required_device_extensions.data(),  // Enabled extensions
        (VkPhysicalDeviceFeatures *)standard_features_ptr,                               // Requested device features
    };

    VkResult result = vkCreateDevice(*physical_device, &device_create_info, alloc_callbacks, device);
    if (result != VK_SUCCESS) {
        debug(user_context) << "Vulkan: vkCreateDevice failed with return code: " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_interface_no_device;
    }

    vk_load_vulkan_device_functions(user_context, *device);
    if (vkAllocateMemory == nullptr) {
        error(user_context) << "Vulkan: Failed to resolve device API methods for driver!\n";
        return halide_error_code_symbol_not_found;
    }

    // [CEYX-FORK] Publish every lane queue; the cached queue is lane queue 0.
    for (uint32_t n = 0; n < lane_queue_count; ++n) {
        vkGetDeviceQueue(*device, *queue_family_index, n, &vulkan_queues[n]);
    }
    vulkan_queue_count = lane_queue_count;
    *queue = vulkan_queues[0];
    debug(user_context) << "  created " << lane_queue_count << " compute queues for decode lanes\n";
    return halide_error_code_success;
}

int vk_destroy_device(void *user_context, VkDevice device, const VkAllocationCallbacks *alloc_callbacks) {
    debug(user_context) << " vk_destroy_device (user_context: " << user_context << ", device: " << (void *)device << ", alloc_callbacks: " << (void *)alloc_callbacks << ")\n";
    vkDestroyDevice(device, alloc_callbacks);
    vk_unload_vulkan_device_functions(user_context);
    return halide_error_code_success;
}

// Initializes the context (used by the default implementation of halide_acquire_context)
int vk_create_context(void *user_context, VulkanMemoryAllocator **allocator,
                      VkInstance *instance, VkDevice *device, VkPhysicalDevice *physical_device,
                      VkQueue *queue, uint32_t *queue_family_index, VkDebugUtilsMessengerEXT *messenger) {

    debug(user_context) << " vk_create_context (user_context: " << user_context << ")\n";

    if (vkCreateInstance == nullptr) {
        vk_load_vulkan_loader_functions(user_context);
        if (vkCreateInstance == nullptr) {
            error(user_context) << "Vulkan: Failed to resolve loader library methods to create instance!\n";
            return halide_error_code_symbol_not_found;
        }
    }

    StringTable requested_layers;
    uint32_t requested_layer_count = vk_get_requested_layers(user_context, requested_layers);
    debug(user_context) << "  requested " << requested_layer_count << " layers for instance!\n";
    for (int n = 0; n < (int)requested_layer_count; ++n) {
        debug(user_context) << "   layer: " << requested_layers[n] << "\n";
    }

    const VkAllocationCallbacks *alloc_callbacks = halide_vulkan_get_allocation_callbacks(user_context);
    int error_code = vk_create_instance(user_context, requested_layers, instance, alloc_callbacks);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to create instance for context!\n";
        return error_code;
    }

    // [CEYX-FORK] On a failure before a device exists, destroy the instance and
    // clear it: a non-null cached instance tells the next acquire that a
    // context exists, which then hands out a null device and allocator (note 8).
    error_code = vk_select_device_for_context(user_context, instance, device, physical_device, queue_family_index);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to select device for context!\n";
        vk_destroy_instance(user_context, *instance, alloc_callbacks);
        *instance = nullptr;
        return error_code;
    }

    error_code = vk_create_device(user_context, requested_layers, instance, device, queue, physical_device, queue_family_index, alloc_callbacks);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to create device for context!\n";
        vk_destroy_instance(user_context, *instance, alloc_callbacks);
        *instance = nullptr;
        return error_code;
    }

    *allocator = vk_create_memory_allocator(user_context, *device, *physical_device, alloc_callbacks);
    if (*allocator == nullptr) {
        error(user_context) << "Vulkan: Failed to create memory allocator for device!\n";
        return halide_error_code_generic_error;
    }

    vk_create_debug_utils_messenger(user_context, *instance, *allocator, messenger);
    return halide_error_code_success;
}

// Destroys the context and all associated resources (used by halide_vulkan_device_release)
// NOTE: This should be called inside an acquire_context/release_context scope
int vk_destroy_context(void *user_context, VulkanMemoryAllocator *allocator,
                       VkInstance instance, VkDevice device, VkPhysicalDevice physical_device,
                       VkQueue queue, VkDebugUtilsMessengerEXT messenger) {

    debug(user_context)
        << "vk_destroy_context (user_context: " << user_context << ")\n";

    if (vkCreateInstance == nullptr) {
        return halide_error_code_success;
    }

    // [CEYX-FORK] vkDeviceWaitIdle covers every lane queue; no per-queue wait (note 4).
    // It needs external synchronization of every queue: hold every queue lock (note 11).
    if (device != VK_NULL_HANDLE) {
        for (uint32_t n = 0; n < vulkan_queue_count; ++n) {
            halide_mutex_lock(&vulkan_queue_submit_locks[n]);
        }
        VkResult result = vkDeviceWaitIdle(device);
        for (uint32_t n = vulkan_queue_count; n > 0; --n) {
            halide_mutex_unlock(&vulkan_queue_submit_locks[n - 1]);
        }
        if (result == VK_ERROR_DEVICE_LOST) {
            ceyx_gpu_device_mark_lost("vulkan:vkDeviceWaitIdle");
        }
        if (result != VK_SUCCESS) {
            error(user_context) << "Vulkan: vkDeviceWaitIdle returned " << vk_get_error_name(result) << "\n";
            return halide_error_code_generic_error;
        }
    }

    if (allocator != nullptr) {
        vk_destroy_shader_modules(user_context, allocator);
        // [CEYX-FORK] The messenger reads allocator->callbacks(), so it must be
        // destroyed before the allocator (upstream frees the allocator first:
        // heap-use-after-free reported by ThreadSanitizer at device release).
        vk_destroy_debug_utils_messenger(user_context, instance, allocator, messenger);
        vk_destroy_memory_allocator(user_context, allocator);
    }

    const VkAllocationCallbacks *alloc_callbacks = halide_vulkan_get_allocation_callbacks(user_context);
    if (device != VK_NULL_HANDLE) {
        vk_destroy_lanes(user_context, device, alloc_callbacks);  // [CEYX-FORK] fences die before the device
        vk_destroy_device(user_context, device, alloc_callbacks);
    }
    if (instance != VK_NULL_HANDLE) {
        vk_destroy_instance(user_context, instance, alloc_callbacks);
    }
    return halide_error_code_success;
}

// --------------------------------------------------------------------------

VKAPI_ATTR VkBool32 VKAPI_CALL vk_debug_utils_messenger_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT message_severity,
    VkDebugUtilsMessageTypeFlagsEXT message_type,
    const VkDebugUtilsMessengerCallbackDataEXT *callback_data,
    void *user_data) {
    if (message_severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        print(user_data) << "Vulkan [WARNING]: (user_context=" << user_data << ", "
                         << "id=" << callback_data->messageIdNumber << ", "
                         << "name:" << callback_data->pMessageIdName << ") "
                         << callback_data->pMessage << "\n";
    } else if (message_severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        print(user_data) << "Vulkan [ERROR]: (user_context=" << user_data << ", "
                         << "id=" << callback_data->messageIdNumber << ", "
                         << "name:" << callback_data->pMessageIdName << ") "
                         << callback_data->pMessage << "\n";
    } else {

        debug(user_data) << "Vulkan [DEBUG]: (user_context=" << user_data << ", "
                         << "id=" << callback_data->messageIdNumber << ", "
                         << "name:" << callback_data->pMessageIdName << ") "
                         << callback_data->pMessage << "\n";
    }
    return VK_FALSE;
}

VkResult vk_create_debug_utils_messenger(void *user_context, VkInstance instance, VulkanMemoryAllocator *allocator, VkDebugUtilsMessengerEXT *messenger) {
    PFN_vkCreateDebugUtilsMessengerEXT func = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT");
    if (func != nullptr) {
        debug(user_context) << "Vulkan: Registering Debug Utils Messenger ... \n";
        VkDebugUtilsMessengerCreateInfoEXT create_info{};
        create_info.flags = 0;
        create_info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        create_info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        create_info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        create_info.pfnUserCallback = vk_debug_utils_messenger_callback;
        create_info.pUserData = user_context;
        return func(instance, &create_info, allocator->callbacks(), messenger);
    } else {
        debug(user_context) << "Vulkan: Debug Utils Messenger extension unavailable!\n";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
}

void vk_destroy_debug_utils_messenger(void *user_context, VkInstance instance, VulkanMemoryAllocator *allocator, VkDebugUtilsMessengerEXT messenger) {
    PFN_vkDestroyDebugUtilsMessengerEXT func = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT");
    if (func != nullptr) {
        debug(user_context) << "Vulkan: Destroying Debug Utils Messenger ...\n";
        func(instance, messenger, allocator->callbacks());
    }
}

// --------------------------------------------------------------------------

}  // namespace
}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

#endif  /// HALIDE_RUNTIME_VULKAN_CONTEXT_H
