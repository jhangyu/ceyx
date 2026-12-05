// =============================================================================
// [CEYX-FORK] Forked copy of Halide v22.1.0 src/runtime/vulkan.cpp
// Upstream: https://github.com/halide/Halide/blob/v22.1.0/src/runtime/vulkan.cpp
// Pristine copy: ./upstream/vulkan.cpp (diff against it for the delta).
//
// This TU IS the Halide Vulkan runtime module of every Vulkan build (Windows,
// Linux, Android). CMake generates the Halide runtime archive for the AOT
// target WITHOUT the vulkan feature and appends this object to it, so there
// is exactly one Vulkan module and no symbol override (see README.md).
//
// Changes vs upstream (all tagged [CEYX-FORK]):
//   1. vulkan_context.h / vulkan_memory.h / vulkan_internal.h /
//      vulkan_resources.h are the patched sibling copies (decode lanes,
//      allocator lock, refcounted block mapping, per-lane kernel state,
//      pipeline-cache usage). Each header lists its own changes.
//   2. Concurrency: halide_default_vulkan_acquire_context (the default behind
//      upstream's halide_set_vulkan_acquire_context hook) no longer holds a lock
//      until release; thread_lock guards context creation / destruction only.
//      Every submit goes through vk_submit_and_wait (lane queue + lane fence).
//      No vkQueueWaitIdle remains; halide_vulkan_device_sync is a no-op
//      because every entry point waits for its own work before returning.
//   3. halide_vulkan_run uses the calling lane's descriptor set, pipeline and
//      scalar-argument buffer; shared per-module objects (descriptor set
//      layouts, pipeline layout) are created once under shader_setup_lock.
//   4. halide_vulkan_wrap_vk_buffer builds a real region (VulkanExternalRegion)
//      instead of storing the raw VkBuffer in buf->device, which every
//      consumer reads as a MemoryRegion pointer. halide_vulkan_get_vk_buffer
//      returns the VkBuffer; detach and device_free release only the wrapper.
//   5. halide_vulkan_device_release: flush + destroy the persistent pipeline
//      cache before the VkDevice is destroyed.
//   6. New extern "C" exports: dng_vk_pipeline_cache_set_path / _save /
//      _status / _loaded_bytes / _prepare (used by dng_ffi_api.cpp and
//      dng_pipeline.cpp via weak references).
//   7. halide_vulkan_cleanup (the at-exit destructor) is replaced by
//      halide_vulkan_release_at_exit, registered with atexit at first context
//      creation. It is a safety net only; the host still owns the release
//      (see the note at halide_vulkan_release_at_exit).
//   8. halide_vulkan_device_malloc does not zero-fill the region (upstream
//      records and submits a vkCmdFillBuffer per allocation, also when it
//      reuses a region). Device memory is uninitialized as on Metal: Halide
//      writes every intermediate before reading it, and a Stage3 60 MP decode
//      spent 13 ms on Mali filling its 363 MB demosaic intermediate.
//   9. Staging memory (both directions) and scalar-argument buffers take
//      their memory type from the host-visible rule (vulkan_memory.h note 7):
//      a HOST_CACHED type wherever the device exposes one, on unified and
//      discrete devices alike. Device-to-host staging is read after
//      vkInvalidateMappedMemoryRanges (vulkan_memory.h note 6); host-to-device
//      staging and scalar arguments are flushed after the CPU writes them
//      (vulkan_memory.h note 8). Upstream staged through HOST_COHERENT memory,
//      which is uncached on a device with no coherent cached type (Mali): the
//      CPU read 146 MB of a Stage3 readback at ~1.5 GB/s.
//  10. Every dispatch and every device copy ends with a SHADER_WRITE or
//      TRANSFER_WRITE -> HOST_READ memory barrier (vk_record_host_read_barrier,
//      vulkan_resources.h note 7). Upstream relied on the fence wait alone,
//      which the Vulkan spec says does not make device writes visible to the
//      host; the barrier plus the fence wait plus the invalidate does.
//  11. New extern "C" exports halide_vulkan_set_unified_memory_model (called
//      by vulkan_device_selection.cpp when the capability record is published) and
//      halide_vulkan_host_visible_memory_type_rank (the one host-visible
//      memory-type rule, vulkan_memory.h note 7, used by
//      raw_persistent_device_arena.cpp).
//  12. halide_vulkan_acquire_context calls ceyx_vulkan_select_device()
//      (src/pipeline/vulkan_device_selection.cpp) when a context is requested
//      before a device UUID is set, so every process selects the device and
//      sets the memory model before the runtime opens a device or allocates,
//      including images that call AOT kernels directly.
//  13. Background pipeline compile (src/pipeline/gpu_pipeline_precompile.h,
//      vulkan_resources.h note 9): halide_vulkan_run calls
//      ceyx_gpu_precompile_wait / _created around its lane's first creation of
//      a pipeline; new exports ceyx_gpu_precompile_compile_entry (creates one
//      entry point's pipeline into the persistent pipeline cache and destroys
//      it again), ceyx_gpu_precompile_entry_code_bytes (one kernel's SPIR-V
//      size, the compile cost key) and ceyx_gpu_pipeline_cache_path (the
//      cache file path, next to which the used-pipeline list lives). The shared per-module layouts
//      are created by vk_ensure_shared_module_layouts, used by both. The
//      module header is read by vk_read_module_header (vulkan_resources.h),
//      used by vk_compile_kernel_module and the code-size export.
//  14. Shader modules on first use (vulkan_resources.h note 10): halide_vulkan_run
//      and ceyx_gpu_precompile_compile_entry find their entry point through
//      vk_find_entry_point, which creates the kernel's shader module the first
//      time any caller asks for it. Upstream creates every kernel's module
//      when the pipeline's kernels are initialized, also the ones the process
//      never runs.
//  15. Release when done (vulkan_memory.h note 11): new exports
//      halide_vulkan_set_decode_active (the host's decode slot pool reports
//      when the first decode starts waiting and when the last one finishes;
//      the finish frees every empty block through
//      halide_vulkan_release_unused_device_allocations) and
//      halide_vulkan_debug_pool_census (block counts for the release test).
// =============================================================================

#include "HalideRuntimeVulkan.h"

#include "device_buffer_utils.h"
#include "device_interface.h"
#include "runtime_internal.h"
#include "vulkan_context.h"
#include "vulkan_extensions.h"
#include "vulkan_internal.h"
#include "vulkan_memory.h"
#include "vulkan_resources.h"

// [CEYX-FORK] upstream/vulkan_extensions.h includes "vulkan_internal.h" from
// its own directory; vulkan_context.h includes this directory's copy first so
// it owns the include guard. Fail the build if that ordering ever breaks.
#if !defined(HALIDE_RUNTIME_VULKAN_INTERNAL_IS_CEYX_FORK)
#error "upstream/vulkan_internal.h was included instead of the fork copy"
#endif

using namespace Halide::Runtime::Internal::Vulkan;

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {
// [CEYX-FORK] Guards one-time creation of shared per-module objects in
// halide_vulkan_run (descriptor set layouts, pipeline layout).
WEAK halide_mutex shader_setup_lock;
// [CEYX-FORK] note 14. Guards the first-use creation of a kernel's shader
// module (vk_find_entry_point); separate from shader_setup_lock so a module
// creation never holds up the layout check every dispatch makes.
WEAK halide_mutex shader_module_create_lock;

// [CEYX-FORK] notes 3 and 13. The module's shared objects (every entry point's
// descriptor set layout, the pipeline layout), created once under
// shader_setup_lock; used by halide_vulkan_run and the background compile.
WEAK int vk_ensure_shared_module_layouts(void *user_context, VulkanMemoryAllocator *allocator,
                                         VulkanCompiledShaderModule *shader_module) {
    if (shader_module->descriptor_set_layouts == nullptr) {
        error(user_context) << "Vulkan: Missing descriptor set layouts! Unable to proceed!\n";
        return halide_error_code_internal_error;
    }
    ScopedMutexLock lock(&shader_setup_lock);
    if (shader_module->pipeline_layout != VK_NULL_HANDLE) {
        return halide_error_code_success;
    }
    for (uint32_t n = 0; n < shader_module->shader_count; ++n) {
        if (((void *)shader_module->descriptor_set_layouts[n]) == VK_NULL_HANDLE) {
            uint32_t uniform_buffer_count = shader_module->shader_bindings[n].uniform_buffer_count;
            uint32_t storage_buffer_count = shader_module->shader_bindings[n].storage_buffer_count;
            debug(user_context) << " creating descriptor set layout [" << n << "] " << shader_module->shader_bindings[n].entry_point_name << "\n";
            int error_code = vk_create_descriptor_set_layout(user_context, allocator, uniform_buffer_count, storage_buffer_count, &(shader_module->descriptor_set_layouts[n]));
            if (error_code != halide_error_code_success) {
                error(user_context) << "Vulkan: Failed to create descriptor set layout!\n";
                return error_code;
            }
        }
    }
    int error_code = vk_create_pipeline_layout(user_context, allocator, shader_module->shader_count, shader_module->descriptor_set_layouts, &(shader_module->pipeline_layout));
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to create pipeline layout!\n";
    }
    return error_code;
}

// [CEYX-FORK] note 14. Finds the entry point entry_name: the kernel of that
// name in the module header, whose shader module is created here at its first
// use (double-checked under shader_module_create_lock; the module pointer is
// published with release order, so a reader that sees it sees the finished
// module).
// Success with *shader_module == nullptr: no kernel or entry point of that name.
WEAK int vk_find_entry_point(void *user_context, VulkanCompilationCacheEntry *cache_entry, const char *entry_name,
                             VulkanCompiledShaderModule **shader_module, uint32_t *entry_point_index) {
    *shader_module = nullptr;
    for (uint32_t m = 0; m < cache_entry->module_count; m++) {
        const VulkanKernelSource *kernel = cache_entry->kernel_sources + m;
        if (strncmp(kernel->name, entry_name, kernel->name_bytes) != 0) {
            continue;
        }
        VulkanCompiledShaderModule *compiled = __atomic_load_n(cache_entry->compiled_modules + m, __ATOMIC_ACQUIRE);
        if (compiled == nullptr) {
            ScopedMutexLock lock(&shader_module_create_lock);
            compiled = cache_entry->compiled_modules[m];
            if (compiled == nullptr) {
                compiled = vk_compile_shader_module(user_context, cache_entry->allocator, kernel->binary, (int)kernel->binary_size);
                if (compiled == nullptr) {
                    error(user_context) << "Vulkan: Failed to compile the shader module of kernel '" << entry_name << "'!\n";
                    return halide_error_code_generic_error;
                }
                __atomic_store_n(cache_entry->compiled_modules + m, compiled, __ATOMIC_RELEASE);
            }
        }
        for (uint32_t n = 0; n < compiled->shader_count; ++n) {
            if (strcmp(compiled->shader_bindings[n].entry_point_name, entry_name) == 0) {
                *shader_module = compiled;
                *entry_point_index = n;
                return halide_error_code_success;
            }
        }
    }
    return halide_error_code_success;
}
}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

// --------------------------------------------------------------------------

extern "C" {

// [CEYX-FORK] defined below; halide_vulkan_device_free forwards wrapped buffers to it
WEAK int halide_vulkan_detach_vk_buffer(void *user_context, halide_buffer_t *buf);

// [CEYX-FORK] Exit release (note 7). The runtime is freestanding, so the C
// library's atexit is declared here.
int atexit(void (*function)(void));
WEAK void halide_vulkan_release_at_exit();

// [CEYX-FORK] note 12. Ceyx's Vulkan device selection
// (src/pipeline/vulkan_device_selection.cpp). Not WEAK: an image that links
// this runtime without the selection fails to link.
bool ceyx_vulkan_select_device();

// [CEYX-FORK] vulkan_context.h note 11. The display surface's queue submit:
// the one locked entry every vkQueueSubmit of the process goes through.
WEAK int ceyx_vulkan_queue_submit(VkQueue queue, uint32_t submit_count, const VkSubmitInfo *submits, VkFence fence) {
    return vk_queue_submit_locked(nullptr, queue, submit_count, submits, fence);
}
WEAK bool halide_vulkan_release_at_exit_registered = false;

// --------------------------------------------------------------------------

// The default implementation of halide_acquire_vulkan_context uses
// the global pointers above, and serializes access with a spin lock.
// Overriding implementations of acquire/release must implement the
// following behavior:

//  - halide_acquire_vulkan_context should always store a valid
//   instance/device/queue in the corresponding out parameters,
//   or return an error code.
// - A call to halide_acquire_vulkan_context is followed by a matching
//   call to halide_release_vulkan_context. halide_acquire_vulkan_context
//   should block while a previous call (if any) has not yet been
//   released via halide_release_vulkan_context.
//
// [CEYX-FORK] This implementation does NOT serialize callers: it only creates
// the context once under thread_lock. Concurrent callers are made safe by
// decode lanes (vulkan_context.h), the allocator mutex (vulkan_memory.h) and
// per-lane kernel state (vulkan_resources.h).
WEAK int halide_default_vulkan_acquire_context(void *user_context,
                                               halide_vulkan_memory_allocator **allocator,
                                               VkInstance *instance,
                                               VkDevice *device,
                                               VkPhysicalDevice *physical_device,
                                               VkQueue *queue,
                                               uint32_t *queue_family_index,
                                               VkDebugUtilsMessengerEXT *messenger,
                                               bool create) {
#ifdef DEBUG_RUNTIME
    halide_start_clock(user_context);
#endif
    halide_debug_assert(user_context, instance != nullptr);
    halide_debug_assert(user_context, device != nullptr);
    halide_debug_assert(user_context, queue != nullptr);
    halide_debug_assert(user_context, &thread_lock != nullptr);
    // [CEYX-FORK] note 12. No device chosen yet: Ceyx selects it, which sets
    // the device UUID, creates the context through this function and sets the
    // memory model. Called before thread_lock, which that creation takes.
    uint8_t selected_device_uuid[VK_UUID_SIZE];
    if (create && !halide_vulkan_get_device_uuid(selected_device_uuid) && !ceyx_vulkan_select_device()) {
        error(user_context) << "Vulkan: context requested before a device was selected, and"
                            << " ceyx_vulkan_select_device() selected none (expected a usable Vulkan device)\n";
        return halide_error_code_device_interface_no_device;
    }
    // [CEYX-FORK] thread_lock covers creation and the snapshot only (note 2).
    ScopedMutexLock lock(&thread_lock);

    // If the context has not been initialized, initialize it now.
    if ((cached_instance == nullptr) && create) {
        int error_code = vk_create_context(user_context,
                                           reinterpret_cast<VulkanMemoryAllocator **>(&cached_allocator),
                                           &cached_instance,
                                           &cached_device,
                                           &cached_physical_device,
                                           &cached_queue,
                                           &cached_queue_family_index,
                                           &cached_messenger);
        if (error_code != halide_error_code_success) {
            debug(user_context) << "halide_vulkan_acquire_context: FAILED to create context!\n";
            return error_code;
        }
        // [CEYX-FORK] Registered after the driver loaded and set up its
        // statics, so the exit release runs before their teardown (note 7).
        if (!halide_vulkan_release_at_exit_registered) {
            halide_vulkan_release_at_exit_registered = true;
            atexit(halide_vulkan_release_at_exit);
        }
    }

    *allocator = cached_allocator;
    *instance = cached_instance;
    *device = cached_device;
    *physical_device = cached_physical_device;
    *queue = cached_queue;
    *queue_family_index = cached_queue_family_index;
    *messenger = cached_messenger;
    return halide_error_code_success;
}

WEAK int halide_default_vulkan_release_context(void *user_context, VkInstance instance, VkDevice device, VkQueue queue, VkDebugUtilsMessengerEXT messenger) {
    // [CEYX-FORK] Nothing to release: acquire holds no lock past its return.
    return halide_error_code_success;
}

}  // extern "C"

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {

WEAK halide_vulkan_acquire_context_t acquire_context = halide_default_vulkan_acquire_context;
WEAK halide_vulkan_release_context_t release_context = halide_default_vulkan_release_context;

}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

WEAK int halide_vulkan_acquire_context(void *user_context,
                                       halide_vulkan_memory_allocator **allocator,
                                       VkInstance *instance,
                                       VkDevice *device,
                                       VkPhysicalDevice *physical_device,
                                       VkQueue *queue,
                                       uint32_t *queue_family_index,
                                       VkDebugUtilsMessengerEXT *messenger,
                                       bool create) {
    return Vulkan::acquire_context(user_context, allocator, instance, device,
                                   physical_device, queue, queue_family_index, messenger, create);
}

WEAK halide_vulkan_acquire_context_t halide_set_vulkan_acquire_context(halide_vulkan_acquire_context_t handler) {
    halide_vulkan_acquire_context_t result = Vulkan::acquire_context;
    Vulkan::acquire_context = handler;
    return result;
}

WEAK int halide_vulkan_release_context(void *user_context, VkInstance instance, VkDevice device, VkQueue queue, VkDebugUtilsMessengerEXT messenger) {
    return Vulkan::release_context(user_context, instance, device, queue, messenger);
}

WEAK halide_vulkan_release_context_t halide_set_vulkan_release_context(halide_vulkan_release_context_t handler) {
    halide_vulkan_release_context_t result = Vulkan::release_context;
    Vulkan::release_context = handler;
    return result;
}

WEAK bool halide_vulkan_is_initialized() {
    halide_mutex_lock(&thread_lock);
    bool is_initialized = (cached_instance != nullptr) && (cached_device != nullptr);
    halide_mutex_unlock(&thread_lock);
    return is_initialized;
}

// [CEYX-FORK] header note 11. The effective memory model of the selected
// device; the host-visible memory-type rule matches DEVICE_LOCAL against it.
WEAK void halide_vulkan_set_unified_memory_model(bool unified_memory) {
    __atomic_store_n(&vulkan_unified_memory_model, unified_memory ? 1 : 0, __ATOMIC_RELEASE);
}

// [CEYX-FORK] header note 11. The host-visible memory-type rule
// (vulkan_memory.h note 7) for allocations made outside this runtime (the
// decode arena). -1 = not host-visible or the memory model is not set yet.
WEAK int halide_vulkan_host_visible_memory_type_rank(uint32_t property_flags) {
    const int unified_memory_model = __atomic_load_n(&vulkan_unified_memory_model, __ATOMIC_ACQUIRE);
    if (unified_memory_model < 0) {
        error(nullptr) << "Vulkan: host-visible memory-type rank requested before "
                       << "halide_vulkan_set_unified_memory_model was called\n";
        return -1;
    }
    return vk_host_visible_memory_type_rank(property_flags, unified_memory_model != 0);
}

WEAK int halide_vulkan_device_free(void *user_context, halide_buffer_t *halide_buffer) {
    debug(user_context)
        << "halide_vulkan_device_free (user_context: " << user_context
        << ", halide_buffer: " << halide_buffer << ")\n";

    // halide_vulkan_device_free, at present, can be exposed to clients and they
    // should be allowed to call halide_vulkan_device_free on any halide_buffer_t
    // including ones that have never been used with a GPU.
    if (halide_buffer->device == 0) {
        return halide_error_code_success;
    }

    // [CEYX-FORK] A wrapped buffer owns only its wrapper (note 4).
    if (vk_external_region_of(reinterpret_cast<MemoryRegion *>(halide_buffer->device)) != nullptr) {
        return halide_vulkan_detach_vk_buffer(user_context, halide_buffer);
    }

    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_before = halide_current_time_ns(user_context);
#endif

    // get the allocated region for the device
    MemoryRegion *device_region = reinterpret_cast<MemoryRegion *>(halide_buffer->device);
    MemoryRegion *memory_region = ctx.allocator->owner_of(user_context, device_region);
    if (ctx.allocator && memory_region && memory_region->handle) {
        if (halide_can_reuse_device_allocations(user_context)) {
            ctx.allocator->release(user_context, memory_region);
        } else {
            ctx.allocator->reclaim(user_context, memory_region);
        }
    }
    halide_buffer->device = 0;
    halide_buffer->device_interface->impl->release_module();
    halide_buffer->device_interface = nullptr;

#ifdef DEBUG_RUNTIME
    debug(user_context) << "Vulkan: Released memory for device region ("
                        << "user_context: " << user_context << ", "
                        << "buffer: " << halide_buffer << ", "
                        << "size_in_bytes: " << (uint64_t)device_region->allocation.size << ")\n";

    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif

    return halide_error_code_success;
}

WEAK int halide_vulkan_compute_capability(void *user_context, int *major, int *minor) {
    debug(user_context) << " halide_vulkan_compute_capability (user_context: " << user_context << ")\n";
    return vk_find_compute_capability(user_context, major, minor);
}

WEAK int halide_vulkan_initialize_kernels(void *user_context, void **state_ptr, const char *src, int size) {
    debug(user_context)
        << "halide_vulkan_init_kernels (user_context: " << user_context
        << ", state_ptr: " << state_ptr
        << ", program: " << (void *)src
        << ", size: " << size << "\n";

    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_before = halide_current_time_ns(user_context);
#endif
    debug(user_context) << "halide_vulkan_initialize_kernels got compilation_cache mutex.\n";

    VulkanCompilationCacheEntry *cache_entry = nullptr;
    if (!compilation_cache.kernel_state_setup(user_context, state_ptr, ctx.device, cache_entry,
                                              Halide::Runtime::Internal::Vulkan::vk_compile_kernel_module,
                                              user_context, ctx.allocator, src, size)) {
        error(user_context) << "Vulkan: Failed to setup compilation cache!\n";
        return halide_error_code_generic_error;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif

    return halide_error_code_success;
}

WEAK void halide_vulkan_finalize_kernels(void *user_context, void *state_ptr) {
    debug(user_context)
        << "halide_vulkan_finalize_kernels (user_context: " << user_context
        << ", state_ptr: " << state_ptr << "\n";

#ifdef DEBUG_RUNTIME
    uint64_t t_before = halide_current_time_ns(user_context);
#endif

    VulkanContext ctx(user_context);
    if (ctx.error == halide_error_code_success) {
        compilation_cache.release_hold(user_context, ctx.device, state_ptr);
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif
}

// Used to generate correct timings when tracing
WEAK int halide_vulkan_device_sync(void *user_context, halide_buffer_t *) {
    debug(user_context) << "halide_vulkan_device_sync (user_context: " << user_context << ")\n";

    // [CEYX-FORK] Every entry point of this runtime waits on its lane fence
    // before returning, so no work submitted by any caller is ever pending
    // here. Waiting on a queue would only stall on other lanes' work (note 2).
    return halide_error_code_success;
}

WEAK int halide_vulkan_device_release(void *user_context) {
    debug(user_context)
        << "halide_vulkan_device_release (user_context: " << user_context << ")\n";

    VulkanMemoryAllocator *allocator = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family_index = 0;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;

    int destroy_status = halide_error_code_success;
    int acquire_status = halide_vulkan_acquire_context(user_context,
                                                       reinterpret_cast<halide_vulkan_memory_allocator **>(&allocator),
                                                       &instance, &device, &physical_device, &queue, &queue_family_index, &messenger, false);

    if (acquire_status == halide_error_code_success) {
        // [CEYX-FORK] acquire no longer holds thread_lock; hold it across the
        // destruction so no caller can create or snapshot the context midway.
        // Callers must be quiescent (no Halide call in flight), as before.
        ScopedMutexLock lock(&thread_lock);
        // Destroy the context if we created it
        if ((instance != VK_NULL_HANDLE) && (instance == cached_instance) && (device == cached_device)) {
            // [CEYX-FORK] Flush the persistent pipeline cache to disk and
            // destroy the VkPipelineCache object before its device dies.
            dng_vkpc_on_device_release(user_context, allocator);
            destroy_status = vk_destroy_context(user_context, allocator, instance, device, physical_device, queue, messenger);
            cached_allocator = nullptr;
            cached_device = VK_NULL_HANDLE;
            cached_physical_device = VK_NULL_HANDLE;
            cached_queue = VK_NULL_HANDLE;
            cached_queue_family_index = 0;
            cached_instance = VK_NULL_HANDLE;
            cached_messenger = VK_NULL_HANDLE;
        }

        halide_vulkan_release_context(user_context, instance, device, queue, messenger);
    }

    return destroy_status;
}

WEAK int halide_vulkan_device_malloc(void *user_context, halide_buffer_t *buf) {
    debug(user_context)
        << "halide_vulkan_device_malloc (user_context: " << user_context
        << ", buf: " << buf << ")\n";

    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

    size_t size = buf->size_in_bytes();
    if (buf->device) {
        MemoryRegion *device_region = (MemoryRegion *)(buf->device);
        if (device_region->allocation.size >= size) {
            debug(user_context) << "Vulkan: Requested allocation for existing device memory ... using existing buffer!\n";
            return halide_error_code_success;
        } else if (vk_external_region_of(device_region) != nullptr) {
            // [CEYX-FORK] A wrapped buffer is never reallocated by the runtime.
            error(user_context) << "Vulkan: Wrapped device buffer is smaller than the requested allocation!\n";
            return halide_error_code_device_malloc_failed;
        } else {
            debug(user_context) << "Vulkan: Requested allocation of different size ... reallocating buffer!\n";
            if (halide_can_reuse_device_allocations(user_context)) {
                ctx.allocator->release(user_context, device_region);
            } else {
                ctx.allocator->reclaim(user_context, device_region);
            }
            buf->device = 0;
        }
    }

    for (int i = 0; i < buf->dimensions; i++) {
        halide_debug_assert(user_context, buf->dim[i].stride >= 0);
    }

#ifdef DEBUG_RUNTIME
    debug(user_context) << "    allocating buffer: ";
    if (buf && buf->dim) {
        debug(user_context) << "extents: ";
        for (int i = 0; i < buf->dimensions; i++) {
            debug(user_context) << buf->dim[i].extent << " ";
        }
        debug(user_context) << "strides: ";
        for (int i = 0; i < buf->dimensions; i++) {
            debug(user_context) << buf->dim[i].stride << " ";
        }
    }
    debug(user_context) << "type: " << buf->type << " "
                        << "size_in_bytes: " << (uint64_t)size << " "
                        << "(or " << (size * 1e-6f) << "MB)\n";

    uint64_t t_before = halide_current_time_ns(user_context);
#endif

    // request uncached device only memory
    MemoryRequest request = {0};
    request.size = size;
    request.properties.usage = MemoryUsage::TransferSrcDst;
    request.properties.caching = MemoryCaching::Uncached;
    request.properties.visibility = MemoryVisibility::DeviceOnly;

    // allocate a new region
    MemoryRegion *device_region = ctx.allocator->reserve(user_context, request);
    if ((device_region == nullptr) || (device_region->handle == nullptr)) {
        error(user_context) << "Vulkan: Failed to allocate device memory!\n";
        return halide_error_code_device_malloc_failed;
    }

    buf->device = (uint64_t)device_region;
    buf->device_interface = &vulkan_device_interface;
    buf->device_interface->impl->use_module();

#ifdef DEBUG_RUNTIME
    debug(user_context)
        << "    allocated device region=" << (void *)device_region << "\n"
        << "    containing device buffer=" << (void *)device_region->handle << "\n"
        << "    for halide buffer " << buf << "\n";
#endif

    // retrieve the buffer from the region
    VkBuffer *device_buffer = reinterpret_cast<VkBuffer *>(device_region->handle);
    if (device_buffer == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve device buffer for device memory!\n";
        return halide_error_code_internal_error;
    }

    // [CEYX-FORK] no zero fill of the region (header note 8).

#ifdef DEBUG_RUNTIME
    debug(user_context) << "Vulkan: Reserved memory for device region ("
                        << "user_context: " << user_context << ", "
                        << "buffer: " << buf << ", "
                        << "size_in_bytes: " << (uint64_t)size << ")\n";

    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif

    return halide_error_code_success;
}

WEAK int halide_vulkan_copy_to_device(void *user_context, halide_buffer_t *halide_buffer) {
    int error_code = halide_vulkan_device_malloc(user_context, halide_buffer);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to allocate device memory!\n";
        return error_code;
    }

    debug(user_context)
        << "halide_vulkan_copy_to_device (user_context: " << user_context
        << ", halide_buffer: " << halide_buffer << ")\n";

    // Acquire the context so we can use the command queue.
    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_before = halide_current_time_ns(user_context);
#endif

    if ((halide_buffer->host == nullptr) || (halide_buffer->device == 0)) {
        error(user_context) << "Vulkan: Missing host/device pointers for halide buffer!\n";
        return halide_error_code_internal_error;
    }
    device_copy copy_helper = make_host_to_device_copy(halide_buffer);

    // We construct a staging buffer to copy into from host memory.  Then,
    // we use vkCmdCopyBuffer() to copy from the staging buffer into the
    // the actual device memory.
    MemoryRequest request = {0};
    request.size = halide_buffer->size_in_bytes();
    request.properties.usage = MemoryUsage::TransferSrc;
    request.properties.caching = MemoryCaching::Cached;  // [CEYX-FORK] vulkan_memory.h note 7
    request.properties.visibility = MemoryVisibility::HostToDevice;

    // allocate a new region
    MemoryRegion *staging_region = ctx.allocator->reserve(user_context, request);
    if ((staging_region == nullptr) || (staging_region->handle == nullptr)) {
        error(user_context) << "Vulkan: Failed to allocate device memory!\n";
        return halide_error_code_device_malloc_failed;
    }

    // map the region to a host ptr
    uint8_t *stage_host_ptr = (uint8_t *)ctx.allocator->map(user_context, staging_region);
    if (stage_host_ptr == nullptr) {
        error(user_context) << "Vulkan: Failed to map host pointer to device memory!\n";
        return halide_error_code_internal_error;
    }

    // copy to the host-visible staging buffer
    copy_helper.dst = (uint64_t)(stage_host_ptr);
    copy_memory(copy_helper, user_context);
    error_code = ctx.allocator->flush_host_writes(user_context, staging_region);  // [CEYX-FORK] vulkan_memory.h note 8
    if (error_code != halide_error_code_success) {
        ctx.allocator->unmap(user_context, staging_region);
        return error_code;
    }

    // retrieve the buffer from the region
    VkBuffer *staging_buffer = reinterpret_cast<VkBuffer *>(staging_region->handle);
    if (staging_buffer == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve staging buffer for device memory!\n";
        return halide_error_code_internal_error;
    }

    // unmap the pointer
    error_code = ctx.allocator->unmap(user_context, staging_region);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to unmap host pointer to device memory!\n";
        return error_code;
    }

    // get the allocated region for the device
    MemoryRegion *device_region = reinterpret_cast<MemoryRegion *>(halide_buffer->device);
    if (device_region == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve device region for buffer!\n";
        return halide_error_code_internal_error;
    }

    MemoryRegion *memory_region = ctx.allocator->owner_of(user_context, device_region);
    if (memory_region == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve memory region for device!\n";
        return halide_error_code_internal_error;
    }

    // retrieve the buffer from the region
    VkBuffer *device_buffer = reinterpret_cast<VkBuffer *>(memory_region->handle);
    if (device_buffer == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve buffer for device memory!\n";
        return halide_error_code_internal_error;
    }

#ifdef DEBUG_RUNTIME
    debug(user_context)
        << "  copying into device region=" << (void *)device_region << "\n"
        << "  containing device buffer=" << (void *)device_buffer << "\n"
        << "  from halide buffer=" << halide_buffer << "\n";
#endif

    ScopedVulkanCommandBufferAndPool cmds(user_context, ctx.allocator, ctx.queue_family_index);
    if (cmds.error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to create command buffer and pool!\n";
        return cmds.error_code;
    }

    // begin the command buffer
    VkCommandBufferBeginInfo command_buffer_begin_info =
        {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,  // struct type
            nullptr,                                      // pointer to struct extending this
            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,  // flags
            nullptr                                       // pointer to parent command buffer
        };

    VkResult result = vkBeginCommandBuffer(cmds.command_buffer, &command_buffer_begin_info);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkBeginCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_buffer_copy_failed;
    }

    // define the src and dst config
    bool from_host = true;
    bool to_host = false;

    uint64_t src_offset = copy_helper.src_begin;
    uint64_t dst_offset = copy_helper.dst_begin + (device_region->indexing.offset * halide_buffer->type.bytes());

    copy_helper.src = (uint64_t)(staging_buffer);
    copy_helper.dst = (uint64_t)(device_buffer);

    // enqueue the copy operation, using the allocated buffers
    error_code = vk_do_multidimensional_copy(user_context, cmds.command_buffer, copy_helper,
                                             src_offset, dst_offset,
                                             halide_buffer->dimensions,
                                             from_host, to_host);

    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: vk_do_multidimensional_copy failed!\n";
        return error_code;
    }

    // end the command buffer
    result = vkEndCommandBuffer(cmds.command_buffer);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkEndCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_buffer_copy_failed;
    }

    //// 13-14. [CEYX-FORK] Submit on this call's lane and wait for it
    error_code = vk_submit_and_wait(user_context, ctx, cmds.command_buffer, "copy to device");
    if (error_code != halide_error_code_success) {
        return halide_error_code_device_buffer_copy_failed;
    }

    //// 15. Reclaim the staging buffer
    if (halide_can_reuse_device_allocations(user_context)) {
        ctx.allocator->release(user_context, staging_region);
    } else {
        ctx.allocator->reclaim(user_context, staging_region);
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif

    return halide_error_code_success;
}

WEAK int halide_vulkan_copy_to_host(void *user_context, halide_buffer_t *halide_buffer) {
#ifdef DEBUG_RUNTIME
    debug(user_context)
        << "halide_copy_to_host (user_context: " << user_context
        << ", halide_buffer: " << halide_buffer << ")\n";
#endif
    if (halide_buffer == nullptr) {
        error(user_context) << "Vulkan: Failed to copy buffer to host ... invalid halide buffer!\n";
        return halide_error_code_copy_to_host_failed;
    }

    // Acquire the context so we can use the command queue. This also avoids multiple
    // redundant calls to enqueue a download when multiple threads are trying to copy
    // the same buffer.
    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_before = halide_current_time_ns(user_context);
#endif
    if ((halide_buffer->host == nullptr) || (halide_buffer->device == 0)) {
        error(user_context) << "Vulkan: Missing host/device pointers for halide buffer!\n";
        return halide_error_code_internal_error;
    }

    device_copy copy_helper = make_device_to_host_copy(halide_buffer);

    // This is the inverse of copy_to_device: we create a staging buffer, copy into
    // it, map it so the host can see it, then copy into the host buffer
    MemoryRequest request = {0};
    request.size = halide_buffer->size_in_bytes();
    request.properties.usage = MemoryUsage::TransferDst;
    request.properties.caching = MemoryCaching::Cached;  // [CEYX-FORK] header note 9
    request.properties.visibility = MemoryVisibility::DeviceToHost;

    // allocate a new region for staging the transfer
    MemoryRegion *staging_region = ctx.allocator->reserve(user_context, request);
    if ((staging_region == nullptr) || (staging_region->handle == nullptr)) {
        error(user_context) << "Vulkan: Failed to allocate device memory!\n";
        return halide_error_code_device_malloc_failed;
    }

    // retrieve the buffer from the region
    VkBuffer *staging_buffer = reinterpret_cast<VkBuffer *>(staging_region->handle);
    if (staging_buffer == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve staging buffer for device memory!\n";
        return halide_error_code_internal_error;
    }

    // get the allocated region for the device
    MemoryRegion *device_region = reinterpret_cast<MemoryRegion *>(halide_buffer->device);
    if (device_region == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve device region for buffer!\n";
        return halide_error_code_internal_error;
    }

    MemoryRegion *memory_region = ctx.allocator->owner_of(user_context, device_region);
    if (memory_region == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve memory region for buffer!\n";
        return halide_error_code_internal_error;
    }

    // retrieve the buffer from the region
    VkBuffer *device_buffer = reinterpret_cast<VkBuffer *>(memory_region->handle);
    if (device_buffer == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve buffer for device memory!\n";
        return halide_error_code_internal_error;
    }

#ifdef DEBUG_RUNTIME
    debug(user_context)
        << "  copying from device region=" << (void *)device_region << "\n"
        << "  containing device buffer=" << (void *)device_buffer << "\n"
        << "  into halide buffer=" << halide_buffer << "\n";
#endif

    ScopedVulkanCommandBufferAndPool cmds(user_context, ctx.allocator, ctx.queue_family_index);
    if (cmds.error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to create command buffer and pool!\n";
        return cmds.error_code;
    }

    // begin the command buffer
    VkCommandBufferBeginInfo command_buffer_begin_info =
        {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,  // struct type
            nullptr,                                      // pointer to struct extending this
            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,  // flags
            nullptr                                       // pointer to parent command buffer
        };

    VkResult result = vkBeginCommandBuffer(cmds.command_buffer, &command_buffer_begin_info);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkBeginCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_buffer_copy_failed;
    }

    // define the src and dst config
    bool from_host = false;
    bool to_host = true;
    uint64_t copy_dst = copy_helper.dst;
    uint64_t src_offset = copy_helper.src_begin + (device_region->indexing.offset * halide_buffer->type.bytes());
    uint64_t dst_offset = copy_helper.dst_begin;

    copy_helper.src = (uint64_t)(device_buffer);
    copy_helper.dst = (uint64_t)(staging_buffer);

    // enqueue the copy operation, using the allocated buffers
    int error_code = vk_do_multidimensional_copy(user_context, cmds.command_buffer, copy_helper,
                                                 src_offset, dst_offset,
                                                 halide_buffer->dimensions,
                                                 from_host, to_host);

    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: vk_do_multidimensional_copy failed!\n";
        return error_code;
    }
    vk_record_host_read_barrier(cmds.command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_TRANSFER_WRITE_BIT);  // [CEYX-FORK] header note 10

    // end the command buffer
    result = vkEndCommandBuffer(cmds.command_buffer);
    if (result != VK_SUCCESS) {
        error(user_context) << "vkEndCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return result;
    }

    //// 13-14. [CEYX-FORK] Submit on this call's lane and wait for it
    error_code = vk_submit_and_wait(user_context, ctx, cmds.command_buffer, "copy to host");
    if (error_code != halide_error_code_success) {
        return halide_error_code_copy_to_device_failed;
    }

    // map the staging region to a host ptr
    uint8_t *stage_host_ptr = (uint8_t *)ctx.allocator->map_for_host_read(user_context, staging_region);
    if (stage_host_ptr == nullptr) {
        error(user_context) << "Vulkan: Failed to map host pointer to device memory!\n";
        return halide_error_code_copy_to_device_failed;
    }

    // copy to the (host-visible/coherent) staging buffer
    copy_helper.dst = copy_dst;
    copy_helper.src = (uint64_t)(stage_host_ptr);
    copy_memory(copy_helper, user_context);

    // unmap the pointer and reclaim the staging region
    error_code = ctx.allocator->unmap(user_context, staging_region);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to umap staging region!\n";
        return error_code;
    }

    if (halide_can_reuse_device_allocations(user_context)) {
        ctx.allocator->release(user_context, staging_region);
    } else {
        ctx.allocator->reclaim(user_context, staging_region);
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif

    return halide_error_code_success;
}

WEAK int halide_vulkan_buffer_copy(void *user_context, struct halide_buffer_t *src,
                                   const struct halide_device_interface_t *dst_device_interface,
                                   struct halide_buffer_t *dst) {
    if (dst->dimensions > MAX_COPY_DIMS) {
        error(user_context) << "Vulkan: Buffer has too many dimensions to copy to/from GPU\n";
        return halide_error_code_buffer_extents_too_large;
    }

    // We only handle copies to Vulkan buffers or to host
    if ((dst_device_interface != nullptr) && (dst_device_interface != &vulkan_device_interface)) {
        error(user_context) << "Vulkan: Unable to copy buffer ... only Vulkan allocated device buffers copying to/from host are supported!\n";
        return halide_error_code_device_buffer_copy_failed;
    }

    if ((src->device_dirty() || src->host == nullptr) && (src->device_interface != &vulkan_device_interface)) {
        // This is handled at the higher level.
        return halide_error_code_incompatible_device_interface;
    }

    bool from_host = (src->device_interface != &vulkan_device_interface) ||
                     (src->device == 0) ||
                     (src->host_dirty() && src->host != nullptr);
    bool to_host = !dst_device_interface;

    if (!(from_host || src->device)) {
        error(user_context) << "Vulkan: halide_vulkan_buffer_copy: invalid copy source\n";
        return halide_error_code_device_buffer_copy_failed;
    }
    if (!(to_host || dst->device)) {
        error(user_context) << "Vulkan: halide_vulkan_buffer_copy: invalid copy destination\n";
        return halide_error_code_device_buffer_copy_failed;
    }

    device_copy copy_helper = make_buffer_copy(src, from_host, dst, to_host);

    int error_code = halide_error_code_success;
    {
        VulkanContext ctx(user_context);
        if (ctx.error != halide_error_code_success) {
            error(user_context) << "Vulkan: Failed to acquire context!\n";
            return ctx.error;
        }

        debug(user_context)
            << "halide_vulkan_buffer_copy (user_context: " << user_context
            << ", src: " << src << ", dst: " << dst << ")\n";

#ifdef DEBUG_RUNTIME
        uint64_t t_before = halide_current_time_ns(user_context);
#endif
        MemoryRegion *staging_region = nullptr;
        MemoryRegion *src_buffer_region = nullptr;
        MemoryRegion *dst_buffer_region = nullptr;

        // [CEYX-FORK] No pre-copy queue wait: every earlier call on any lane
        // already waited for its own work before returning (note 2).

        int error_code = halide_error_code_success;
        if (!from_host && !to_host) {
            // Device only case
            debug(user_context) << " buffer copy from: device to: device\n";

            // get the buffer regions for the device
            src_buffer_region = reinterpret_cast<MemoryRegion *>(src->device);
            dst_buffer_region = reinterpret_cast<MemoryRegion *>(dst->device);

        } else if (!from_host && to_host) {
            // Device to Host
            debug(user_context) << " buffer copy from: device to: host\n";

            // Need to make sure all reads and writes to/from source are complete.
            MemoryRequest request = {0};
            request.size = src->size_in_bytes();

            // NOTE: We may re-use this buffer so enable both src and dst
            request.properties.usage = MemoryUsage::TransferSrcDst;
            request.properties.caching = MemoryCaching::Cached;  // [CEYX-FORK] header note 9
            request.properties.visibility = MemoryVisibility::DeviceToHost;

            // allocate a new region
            staging_region = ctx.allocator->reserve(user_context, request);
            if ((staging_region == nullptr) || (staging_region->handle == nullptr)) {
                error(user_context) << "Vulkan: Failed to allocate device memory!\n";
                return halide_error_code_device_malloc_failed;
            }

            // use the staging region and buffer from the copy destination
            src_buffer_region = reinterpret_cast<MemoryRegion *>(src->device);
            dst_buffer_region = staging_region;

        } else if (from_host && !to_host) {
            // Host to Device
            debug(user_context) << " buffer copy from: host to: device\n";

            // Need to make sure all reads and writes to/from destination are complete.
            MemoryRequest request = {0};
            request.size = src->size_in_bytes();

            // NOTE: We may re-use this buffer so enable both src and dst
            request.properties.usage = MemoryUsage::TransferSrcDst;
            request.properties.caching = MemoryCaching::Cached;  // [CEYX-FORK] vulkan_memory.h note 7
            request.properties.visibility = MemoryVisibility::HostToDevice;

            // allocate a new region
            staging_region = ctx.allocator->reserve(user_context, request);
            if ((staging_region == nullptr) || (staging_region->handle == nullptr)) {
                error(user_context) << "Vulkan: Failed to allocate device memory!\n";
                return halide_error_code_device_malloc_failed;
            }

            // map the region to a host ptr
            uint8_t *stage_host_ptr = (uint8_t *)ctx.allocator->map(user_context, staging_region);
            if (stage_host_ptr == nullptr) {
                error(user_context) << "Vulkan: Failed to map host pointer to device memory!\n";
                return halide_error_code_copy_to_device_failed;
            }

            // copy to the host-visible staging buffer, then restore the dst pointer
            uint64_t copy_dst_ptr = copy_helper.dst;
            copy_helper.dst = (uint64_t)(stage_host_ptr);
            copy_memory(copy_helper, user_context);
            copy_helper.dst = copy_dst_ptr;
            error_code = ctx.allocator->flush_host_writes(user_context, staging_region);  // [CEYX-FORK] vulkan_memory.h note 8
            if (error_code != halide_error_code_success) {
                ctx.allocator->unmap(user_context, staging_region);
                return error_code;
            }

            // unmap the pointer
            error_code = ctx.allocator->unmap(user_context, staging_region);
            if (error_code != halide_error_code_success) {
                error(user_context) << "Vulkan: Failed to unmap staging region!\n";
                return halide_error_code_copy_to_device_failed;
            }

            // use the staging region and buffer from the copy source
            src_buffer_region = staging_region;
            dst_buffer_region = reinterpret_cast<MemoryRegion *>(dst->device);

        } else if (from_host && to_host) {
            debug(user_context) << " buffer copy from: host to: host\n";
            copy_memory(copy_helper, user_context);
            return halide_error_code_success;
        }

        if (src_buffer_region == nullptr) {
            error(user_context) << "Vulkan: Failed to retrieve source buffer for device memory!\n";
            return halide_error_code_internal_error;
        }

        if (dst_buffer_region == nullptr) {
            error(user_context) << "Vulkan: Failed to retrieve destination buffer for device memory!\n";
            return halide_error_code_internal_error;
        }

        // get the owning memory region (that holds the allocation)
        MemoryRegion *src_memory_region = ctx.allocator->owner_of(user_context, src_buffer_region);
        MemoryRegion *dst_memory_region = ctx.allocator->owner_of(user_context, dst_buffer_region);

        // retrieve the buffers from the owning allocation region
        VkBuffer *src_device_buffer = reinterpret_cast<VkBuffer *>(src_memory_region->handle);
        VkBuffer *dst_device_buffer = reinterpret_cast<VkBuffer *>(dst_memory_region->handle);

        ScopedVulkanCommandBufferAndPool cmds(user_context, ctx.allocator, ctx.queue_family_index);
        if (cmds.error_code != halide_error_code_success) {
            error(user_context) << "Vulkan: Failed to create command buffer and pool!\n";
            if (to_host) {
                return halide_error_code_copy_to_host_failed;
            } else {
                return halide_error_code_copy_to_device_failed;
            }
        }

        // begin the command buffer
        VkCommandBufferBeginInfo command_buffer_begin_info =
            {
                VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,  // struct type
                nullptr,                                      // pointer to struct extending this
                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,  // flags
                nullptr                                       // pointer to parent command buffer
            };

        VkResult result = vkBeginCommandBuffer(cmds.command_buffer, &command_buffer_begin_info);
        if (result != VK_SUCCESS) {
            error(user_context) << "Vulkan: vkBeginCommandBuffer returned " << vk_get_error_name(result) << "\n";
            if (to_host) {
                return halide_error_code_copy_to_host_failed;
            } else {
                return halide_error_code_copy_to_device_failed;
            }
        }

        // define the src and dst config
        uint64_t copy_dst = copy_helper.dst;
        uint64_t src_offset = copy_helper.src_begin + (src_buffer_region->indexing.offset * src->type.bytes());
        uint64_t dst_offset = copy_helper.dst_begin + (dst_buffer_region->indexing.offset * dst->type.bytes());

        copy_helper.src = (uint64_t)(src_device_buffer);
        copy_helper.dst = (uint64_t)(dst_device_buffer);

        debug(user_context) << " src region=" << (void *)src_memory_region << " buffer=" << (void *)src_device_buffer << " copy_offset=" << src_offset << "\n";
        debug(user_context) << " dst region=" << (void *)dst_memory_region << " buffer=" << (void *)dst_device_buffer << " copy_offset=" << dst_offset << "\n";

        // enqueue the copy operation, using the allocated buffers
        error_code = vk_do_multidimensional_copy(user_context, cmds.command_buffer, copy_helper,
                                                 src_offset, dst_offset,
                                                 src->dimensions,
                                                 from_host, to_host);

        if (error_code != halide_error_code_success) {
            error(user_context) << "Vulkan: vk_do_multidimensional_copy failed!\n";
            return error_code;
        }
        // [CEYX-FORK] header note 10: every arm, since a device-to-device
        // destination can be host-visible memory (a pool slot) the CPU reads.
        vk_record_host_read_barrier(cmds.command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    VK_ACCESS_TRANSFER_WRITE_BIT);

        // end the command buffer
        result = vkEndCommandBuffer(cmds.command_buffer);
        if (result != VK_SUCCESS) {
            error(user_context) << "vkEndCommandBuffer returned " << vk_get_error_name(result) << "\n";
            if (to_host) {
                return halide_error_code_copy_to_host_failed;
            } else {
                return halide_error_code_copy_to_device_failed;
            }
        }

        //// [CEYX-FORK] submit on this call's lane and wait for it
        error_code = vk_submit_and_wait(user_context, ctx, cmds.command_buffer, "buffer copy");
        if (error_code != halide_error_code_success) {
            if (to_host) {
                return halide_error_code_copy_to_host_failed;
            } else {
                return halide_error_code_copy_to_device_failed;
            }
        }

        if (!from_host && to_host) {
            // map the staging region to a host ptr
            uint8_t *stage_host_ptr = (uint8_t *)ctx.allocator->map_for_host_read(user_context, staging_region);
            if (stage_host_ptr == nullptr) {
                error(user_context) << "Vulkan: Failed to map host pointer to device memory!\n";
                return halide_error_code_internal_error;
            }

            // copy to the (host-visible/coherent) staging buffer
            copy_helper.dst = copy_dst;
            copy_helper.src = (uint64_t)(stage_host_ptr);
            copy_memory(copy_helper, user_context);

            // unmap the pointer and reclaim the staging region
            error_code = ctx.allocator->unmap(user_context, staging_region);
            if (error_code != halide_error_code_success) {
                error(user_context) << "Vulkan: Failed to unmap pointer for staging region!\n";
                return error_code;
            }
        }

        if (staging_region) {
            if (halide_can_reuse_device_allocations(user_context)) {
                error_code = ctx.allocator->release(user_context, staging_region);
            } else {
                error_code = ctx.allocator->reclaim(user_context, staging_region);
            }
        }

        if (error_code != halide_error_code_success) {
            error(user_context) << "Vulkan: Failed to release staging region allocation!\n";
        }

#ifdef DEBUG_RUNTIME
        uint64_t t_after = halide_current_time_ns(user_context);
        debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif
    }

    return error_code;
}

WEAK int halide_vulkan_device_crop(void *user_context,
                                   const struct halide_buffer_t *src,
                                   struct halide_buffer_t *dst) {
    const int64_t offset = calc_device_crop_byte_offset(src, dst);
    return vk_device_crop_from_offset(user_context, src, offset, dst);
}

WEAK int halide_vulkan_device_slice(void *user_context,
                                    const struct halide_buffer_t *src,
                                    int slice_dim, int slice_pos,
                                    struct halide_buffer_t *dst) {
    const int64_t offset = calc_device_slice_byte_offset(src, slice_dim, slice_pos);
    return vk_device_crop_from_offset(user_context, src, offset, dst);
}

WEAK int halide_vulkan_device_release_crop(void *user_context,
                                           struct halide_buffer_t *halide_buffer) {

    debug(user_context)
        << "Vulkan: halide_vulkan_device_release_crop (user_context: " << user_context
        << ", halide_buffer: " << halide_buffer << ")\n";

    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_before = halide_current_time_ns(user_context);
#endif

    // get the allocated region for the device
    MemoryRegion *device_region = reinterpret_cast<MemoryRegion *>(halide_buffer->device);
    if (device_region == nullptr) {
        error(user_context) << "Vulkan: Failed to retrieve device region for buffer!\n";
        return halide_error_code_internal_error;
    }

    int error_code = ctx.allocator->destroy_crop(user_context, device_region);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to destroy crop for device region!\n";
        return error_code;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif

    return halide_error_code_success;
}

WEAK int halide_vulkan_run(void *user_context,
                           void *state_ptr,
                           const char *entry_name,
                           int blocksX, int blocksY, int blocksZ,
                           int threadsX, int threadsY, int threadsZ,
                           int shared_mem_bytes,
                           size_t arg_sizes[],
                           void *args[],
                           int8_t arg_is_buffer[]) {
#ifdef DEBUG_RUNTIME
    debug(user_context)
        << "halide_vulkan_run (user_context: " << user_context << ", "
        << "state_ptr: " << state_ptr << ", "
        << "entry: " << entry_name << ", "
        << "blocks: " << blocksX << "x" << blocksY << "x" << blocksZ << ", "
        << "threads: " << threadsX << "x" << threadsY << "x" << threadsZ << ", "
        << "shmem: " << shared_mem_bytes << "\n";
#endif

    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

#ifdef DEBUG_RUNTIME
    uint64_t t_before = halide_current_time_ns(user_context);
#endif

    // Running a Vulkan pipeline requires a large number of steps
    // and boilerplate.  We save pipeline specific objects alongside the
    // shader module in the compilation cache to avoid re-creating these
    // if used more than once.
    //
    // 1. Lookup the shader module cache entry in the compilation cache
    //    --- If shader module doesn't exist yet, then lookup invokes compile
    //    1a. Locate the correct entry point for the kernel (code modules may contain multiple entry points)
    // 2. If the rest of the cache entry is uninitialized, then create new objects:
    //    2a. Create a descriptor set layout
    //    2b. Create a pipeline layout
    //    2c. Create a compute pipeline
    //    --- Apply specializations to pipeline for shared memory or workgroup sizes
    //    2d. Create a descriptor set
    //    --- The above can be cached between invocations ---
    // 3. Set bindings for buffers and args in the descriptor set
    //    3a. Create the buffer for the scalar params
    //    3b. Copy args into uniform buffer
    //    3c. Update buffer bindings for descriptor set
    // 4. Create a command buffer from the command pool
    // 5. Fill the command buffer with a dispatch call
    //    7a. Bind the compute pipeline
    //    7b. Bind the descriptor set
    //    7c. Add a dispatch to the command buffer
    //    7d. End the command buffer
    // 6. Submit the command buffer to our command queue
    // --- The following isn't the most efficient, but it's what we do in Metal etc. ---
    // 7. Wait until the queue is done with the command buffer
    // 8. Cleanup all temporary objects

    // 1. Get the shader module cache entry
    VulkanCompilationCacheEntry *cache_entry = nullptr;
    bool found = compilation_cache.lookup(ctx.device, state_ptr, cache_entry);
    if (!found || (cache_entry == nullptr)) {
        error(user_context) << "Vulkan: Failed to locate shader module! Unable to proceed!\n";
        return halide_error_code_internal_error;
    }

    // 1a. Locate the correct entry point from the cache ([CEYX-FORK] note 14:
    // creates its shader module at the first use)
    uint32_t entry_point_index = 0;
    VulkanCompiledShaderModule *shader_module = nullptr;
    int error_code = vk_find_entry_point(user_context, cache_entry, entry_name, &shader_module, &entry_point_index);
    if (error_code != halide_error_code_success) {
        return error_code;
    }

    if (shader_module == nullptr) {
        error(user_context) << "Vulkan: Failed to locate shader entry point '" << entry_name << "'! Unable to proceed!\n";
        return halide_error_code_internal_error;
    }

    debug(user_context) << " found entry point ["
                        << (entry_point_index + 1) << " of " << shader_module->shader_count
                        << "] '" << entry_name << "'\n";

    // 2. Create objects for execution
    // 2a/2b. Descriptor set layouts and the pipeline layout ([CEYX-FORK] note 13).
    error_code = vk_ensure_shared_module_layouts(user_context, ctx.allocator, shader_module);
    if (error_code != halide_error_code_success) {
        return error_code;
    }

    // [CEYX-FORK] Everything below runs on this call's lane state only (note 3).
    if (ctx.lane == nullptr) {
        error(user_context) << "Vulkan: Unable to run ... no decode lane bound to the context!\n";
        return halide_error_code_internal_error;
    }

    VulkanDispatchData dispatch_data = {};
    dispatch_data.shared_mem_bytes = shared_mem_bytes;
    dispatch_data.global_size[0] = blocksX;
    dispatch_data.global_size[1] = blocksY;
    dispatch_data.global_size[2] = blocksZ;
    dispatch_data.local_size[0] = threadsX;
    dispatch_data.local_size[1] = threadsY;
    dispatch_data.local_size[2] = threadsZ;

    VulkanShaderBinding *entry_point_binding = (shader_module->shader_bindings + entry_point_index);
    VulkanLaneBinding *lane_binding = &(entry_point_binding->lane_bindings[ctx.lane->index]);

    // [CEYX-FORK] note 13. The lane's first creation of this pipeline waits for
    // a background compile of it in flight (then hits the pipeline cache).
    const bool first_creation_on_lane = (lane_binding->compute_pipeline == VK_NULL_HANDLE);
    if (first_creation_on_lane) {
        ceyx_gpu_precompile_wait(cache_entry->module_source, entry_name);
    }

    // 2c. Setup the compute pipeline (eg override any specializations for shared mem or workgroup size)
    error_code = vk_setup_compute_pipeline(user_context, ctx.allocator, entry_point_binding, &dispatch_data, shader_module->shader_module, shader_module->pipeline_layout, &(lane_binding->compute_pipeline));
    if (first_creation_on_lane) {
        ceyx_gpu_precompile_created(cache_entry->module_source, entry_name, error_code == halide_error_code_success ? 1 : 0);
    }
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to setup compute pipeline!\n";
        return error_code;
    }

    // 2d. Create a descriptor set
    if (lane_binding->descriptor_set == VK_NULL_HANDLE) {

        // Construct a descriptor pool
        //
        // NOTE: while this could be re-used across multiple pipelines, we only know the storage requirements of this kernel's
        //       inputs and outputs ... so create a pool specific to the number of buffers known at this time

        uint32_t uniform_buffer_count = entry_point_binding->uniform_buffer_count;
        uint32_t storage_buffer_count = entry_point_binding->storage_buffer_count;
        error_code = vk_create_descriptor_pool(user_context, ctx.allocator, uniform_buffer_count, storage_buffer_count, &(lane_binding->descriptor_pool));
        if (error_code != halide_error_code_success) {
            error(user_context) << "Vulkan: Unable to create shader module ... failed to create descriptor pool!\n";
            return error_code;
        }

        // Create the descriptor set
        error_code = vk_create_descriptor_set(user_context, ctx.allocator, shader_module->descriptor_set_layouts[entry_point_index], lane_binding->descriptor_pool, &(lane_binding->descriptor_set));
        if (error_code != halide_error_code_success) {
            error(user_context) << "Vulkan: Unable to create shader module ... failed to create descriptor set!\n";
            return error_code;
        }
    }

    // 3a. Create a buffer for the scalar parameters
    if ((lane_binding->args_region == nullptr) && entry_point_binding->uniform_buffer_count) {
        size_t scalar_buffer_size = vk_estimate_scalar_uniform_buffer_size(user_context, arg_sizes, args, arg_is_buffer);
        if (scalar_buffer_size > 0) {
            lane_binding->args_region = vk_create_scalar_uniform_buffer(user_context, ctx.allocator, scalar_buffer_size);
            if (lane_binding->args_region == nullptr) {
                error(user_context) << "Vulkan: Failed to create scalar uniform buffer!\n";
                return halide_error_code_out_of_memory;
            }
        }
    }

    // 3b. Update uniform buffer with scalar parameters
    VkBuffer *args_buffer = nullptr;
    if ((lane_binding->args_region != nullptr) && entry_point_binding->uniform_buffer_count) {
        error_code = vk_update_scalar_uniform_buffer(user_context, ctx.allocator, lane_binding->args_region, arg_sizes, args, arg_is_buffer);
        if (error_code != halide_error_code_success) {
            error(user_context) << "Vulkan: Failed to update scalar uniform buffer!\n";
            return error_code;
        }

        args_buffer = reinterpret_cast<VkBuffer *>(lane_binding->args_region->handle);
        if (args_buffer == nullptr) {
            error(user_context) << "Vulkan: Failed to retrieve scalar args buffer for device memory!\n";
            return halide_error_code_internal_error;
        }
    }

    // 3c. Update buffer bindings for descriptor set
    error_code = vk_update_descriptor_set(user_context, ctx.allocator, args_buffer, entry_point_binding->uniform_buffer_count, entry_point_binding->storage_buffer_count, arg_sizes, args, arg_is_buffer, lane_binding->descriptor_set);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to update descriptor set!\n";
        return error_code;
    }

    // 4. Create a command buffer and pool
    ScopedVulkanCommandBufferAndPool cmds(user_context, ctx.allocator, ctx.queue_family_index);
    if (cmds.error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to create command buffer and pool!\n";
        return cmds.error_code;
    }

    // 5. Fill the command buffer
    error_code = vk_fill_command_buffer_with_dispatch_call(user_context,
                                                           ctx.device, cmds.command_buffer,
                                                           lane_binding->compute_pipeline,
                                                           shader_module->pipeline_layout,
                                                           lane_binding->descriptor_set,
                                                           entry_point_index,
                                                           blocksX, blocksY, blocksZ);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to fill command buffer with dispatch call!\n";
        return error_code;
    }

    // 6-7. [CEYX-FORK] Submit on this call's lane and wait for exactly this work
    error_code = vk_submit_and_wait(user_context, ctx, cmds.command_buffer, entry_name);
    if (error_code != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to submit command buffer!\n";
        return error_code;
    }

#ifdef DEBUG_RUNTIME
    debug(user_context) << "halide_vulkan_run: blocks_allocated="
                        << (uint32_t)ctx.allocator->blocks_allocated() << " "
                        << "bytes_allocated_for_blocks=" << (uint32_t)ctx.allocator->bytes_allocated_for_blocks() << " "
                        << "regions_allocated=" << (uint32_t)ctx.allocator->regions_allocated() << " "
                        << "bytes_allocated_for_regions=" << (uint32_t)ctx.allocator->bytes_allocated_for_regions() << " "
                        << "\n";

    uint64_t t_after = halide_current_time_ns(user_context);
    debug(user_context) << "    Time: " << (t_after - t_before) / 1.0e6 << " ms\n";
#endif
    return halide_error_code_success;
}

WEAK int halide_vulkan_device_and_host_malloc(void *user_context, struct halide_buffer_t *buf) {
    return halide_default_device_and_host_malloc(user_context, buf, &vulkan_device_interface);
}

WEAK int halide_vulkan_device_and_host_free(void *user_context, struct halide_buffer_t *buf) {
    return halide_default_device_and_host_free(user_context, buf, &vulkan_device_interface);
}

// [CEYX-FORK] Registers an externally created VkBuffer as this buffer's device
// allocation (note 4). The VkBuffer must cover buf->size_in_bytes() bytes from
// its start, stay alive until detach, and come from the runtime's VkDevice
// (halide_vulkan_acquire_context). The runtime never frees it.
WEAK int halide_vulkan_wrap_vk_buffer(void *user_context, struct halide_buffer_t *buf, uint64_t vk_buffer) {
    halide_debug_assert(user_context, buf->device == 0);
    if (buf->device != 0) {
        error(user_context) << "Vulkan: Unable to wrap buffer ... invalid device pointer!\n";
        return halide_error_code_device_wrap_native_failed;
    }
    if (vk_buffer == 0) {
        error(user_context) << "Vulkan: Unable to wrap buffer ... null VkBuffer!\n";
        return halide_error_code_device_wrap_native_failed;
    }
    VulkanExternalRegion *external = (VulkanExternalRegion *)halide_malloc(user_context, sizeof(VulkanExternalRegion));
    if (external == nullptr) {
        error(user_context) << "Vulkan: Unable to wrap buffer ... out of memory!\n";
        return halide_error_code_out_of_memory;
    }
    memset(external, 0, sizeof(VulkanExternalRegion));
    external->buffer = (VkBuffer)vk_buffer;
    MemoryRegion *region = &(external->block_region.memory);
    region->handle = (void *)&(external->buffer);
    region->allocation.offset = 0;
    region->allocation.size = buf->size_in_bytes();
    region->is_owner = true;
    region->dedicated = true;
    external->block_region.block_ptr = nullptr;  // marks the region as external
    buf->device = (uint64_t)region;
    buf->device_interface = &vulkan_device_interface;
    buf->device_interface->impl->use_module();
    return halide_error_code_success;
}

WEAK int halide_vulkan_detach_vk_buffer(void *user_context, halide_buffer_t *buf) {
    if (buf->device == 0) {
        return halide_error_code_success;
    }
    if (buf->device_interface != &vulkan_device_interface) {
        error(user_context) << "Vulkan: Unable to detach buffer ... invalid device interface!\n";
        return halide_error_code_incompatible_device_interface;
    }
    // [CEYX-FORK] Only buffers created by halide_vulkan_wrap_vk_buffer can be detached.
    VulkanExternalRegion *external = vk_external_region_of(reinterpret_cast<MemoryRegion *>(buf->device));
    if (external == nullptr) {
        error(user_context) << "Vulkan: Unable to detach buffer ... buffer was not wrapped!\n";
        return halide_error_code_device_detach_native_failed;
    }
    halide_free(user_context, external);
    buf->device = 0;
    buf->device_interface->impl->release_module();
    buf->device_interface = nullptr;
    return halide_error_code_success;
}

// [CEYX-FORK] Returns the VkBuffer backing the buffer (wrapped or runtime
// allocated), not the internal region pointer. Byte offset of a crop inside
// that VkBuffer is not reported.
WEAK uintptr_t halide_vulkan_get_vk_buffer(void *user_context, halide_buffer_t *buf) {
    if (buf->device == 0) {
        return 0;
    }
    halide_debug_assert(user_context, buf->device_interface == &vulkan_device_interface);
    MemoryRegion *region = reinterpret_cast<MemoryRegion *>(buf->device);
    MemoryRegion *owner = region->is_owner ? region : reinterpret_cast<MemoryRegion *>(region->handle);
    if ((owner == nullptr) || (owner->handle == nullptr)) {
        return 0;
    }
    return (uintptr_t)(*reinterpret_cast<VkBuffer *>(owner->handle));
}

WEAK const struct halide_device_interface_t *halide_vulkan_device_interface() {
    return &vulkan_device_interface;
}

WEAK halide_device_allocation_pool vulkan_allocation_pool;

WEAK int halide_vulkan_release_unused_device_allocations(void *user_context) {
    debug(user_context)
        << "halide_vulkan_release_unused_device_allocations (user_context: " << user_context
        << ")\n";

    VulkanContext ctx(user_context);
    if (ctx.error != halide_error_code_success) {
        error(user_context) << "Vulkan: Failed to acquire context!\n";
        return ctx.error;
    }

    // collect all unused allocations
    if (ctx.allocator) {
        ctx.allocator->collect(user_context);
    }
    return halide_error_code_success;
}

// [CEYX-FORK] header note 15. Set when the first decode starts waiting for a
// decode slot, cleared when the last one finishes (DecodeSlotPool,
// src/pipeline/decode_context.h). Clearing it frees every empty block; it
// never creates a context.
WEAK int halide_vulkan_set_decode_active(void *user_context, bool active) {
    __atomic_store_n(&vulkan_decode_active, active ? 1 : 0, __ATOMIC_RELEASE);
    if (active || !halide_vulkan_is_initialized()) {
        return halide_error_code_success;
    }
    return halide_vulkan_release_unused_device_allocations(user_context);
}

// [CEYX-FORK] header note 15. Block counts of the allocation pool, for the
// release test (tests/test_vulkan_block_release.cpp). -1 without a context.
WEAK int halide_vulkan_debug_pool_census(void *user_context, uint64_t *blocks, uint64_t *empty_blocks,
                                         uint64_t *most_empty_blocks_of_one_kind) {
    if (!halide_vulkan_is_initialized()) {
        return -1;
    }
    VulkanContext ctx(user_context);
    if ((ctx.error != halide_error_code_success) || (ctx.allocator == nullptr)) {
        return -1;
    }
    const BlockAllocator::Census census = ctx.allocator->census();
    *blocks = census.blocks;
    *empty_blocks = census.empty_blocks;
    *most_empty_blocks_of_one_kind = census.most_empty_blocks_of_one_kind;
    return 0;
}

// [CEYX-FORK] FFI-facing pipeline-cache controls. New strong symbols (not
// present upstream); dng_ffi_api.cpp and dng_pipeline.cpp call them when
// CEYX_HALIDE_VULKAN_BACKEND is defined (set by the halide_runtime target).

// Set (or clear, with nullptr/"") the cache file path. Should be called
// before the first decode/warmup; a later change only affects future saves.
// Returns 0 always (never fails a caller).
int dng_vk_pipeline_cache_set_path(const char *path) {
    ScopedSpinLock lock(&dng_vkpc_lock);
    if (path == nullptr) {
        dng_vkpc_path[0] = '\0';
        return 0;
    }
    size_t n = strlen(path);
    if (n >= sizeof(dng_vkpc_path)) {
        n = sizeof(dng_vkpc_path) - 1;
    }
    memcpy(dng_vkpc_path, path, n);
    dng_vkpc_path[n] = '\0';
    return 0;
}

// [CEYX-FORK] note 13. The effective cache file path (the set path, else
// DNG_VK_PIPELINE_CACHE_PATH), for the used-pipeline list kept next to it.
// 1 = copied, 0 = no file (memory only or disabled), -1 = longer than capacity.
int ceyx_gpu_pipeline_cache_path(char *path, size_t capacity) {
    ScopedSpinLock lock(&dng_vkpc_lock);
    const char *effective_path = dng_vkpc_effective_path();
    if (effective_path == nullptr) {
        return 0;
    }
    const size_t length = strlen(effective_path);
    if (length >= capacity) {
        return -1;
    }
    memcpy(path, effective_path, length + 1);
    return 1;
}

// Serialize the cache to disk if dirty. 0 = saved or nothing to do, -1 = I/O
// or driver failure (informational only; never affects decoding).
int dng_vk_pipeline_cache_save(void) {
    return dng_vkpc_save(nullptr);
}

// Observability bitmask for cache-hit double evidence:
//   bit0 (1) = feature enabled (path resolved, not killed by env)
//   bit1 (2) = VkPipelineCache object exists this session
//   bit2 (4) = cache file was loaded & accepted at creation (cross-launch HIT)
//   bit3 (8) = unsaved pipeline data pending (dirty)
int dng_vk_pipeline_cache_status(void) {
    ScopedSpinLock lock(&dng_vkpc_lock);
    int status = 0;
    if (dng_vkpc_effective_path() != nullptr) {
        status |= 1;
    }
    if (dng_vkpc_handle != VK_NULL_HANDLE) {
        status |= 2;
    }
    if (dng_vkpc_file_was_loaded) {
        status |= 4;
    }
    if (dng_vkpc_dirty) {
        status |= 8;
    }
    return status;
}

// Payload bytes accepted from the cache file at creation (0 = cold start).
int64_t dng_vk_pipeline_cache_loaded_bytes(void) {
    ScopedSpinLock lock(&dng_vkpc_lock);
    return (int64_t)dng_vkpc_loaded_bytes;
}

// [CEYX-FORK] Eagerly create the Vulkan context (if needed) and
// the persistent VkPipelineCache object, so callers can query a meaningful
// cross-launch HIT status (bit 4) BEFORE any dispatch — the cache object is
// otherwise created lazily at first pipeline creation. Used by the warmup
// path to decide whether full-size prewarm dispatches can be skipped.
// Never fails the caller: on any error it simply returns the current status
// (bit 4 unset => callers run the full prewarm, i.e. upstream behavior).
int dng_vk_pipeline_cache_prepare(void) {
    halide_vulkan_memory_allocator *allocator = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family_index = 0;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    int error_code = halide_vulkan_acquire_context(
        nullptr, &allocator, &instance, &device, &physical_device,
        &queue, &queue_family_index, &messenger, true);
    if (error_code == halide_error_code_success) {
        if (allocator != nullptr) {
            (void)dng_vkpc_acquire(nullptr, reinterpret_cast<VulkanMemoryAllocator *>(allocator));
        }
        halide_vulkan_release_context(nullptr, instance, device, queue, messenger);
    }
    return dng_vk_pipeline_cache_status();
}

namespace {

// The Halide runtime archive is generated without the vulkan feature, so this
// TU is the only place the Vulkan allocation pool is registered.
WEAK __attribute__((constructor)) void register_vulkan_allocation_pool() {
    vulkan_allocation_pool.release_unused = &halide_vulkan_release_unused_device_allocations;
    halide_register_device_allocation_pool(&vulkan_allocation_pool);
}

// [CEYX-FORK] note 13. The kernel ceyx_gpu_precompile_entry_code_bytes looks for.
struct CeyxEntryCodeBytesSearch {
    const char *entry_name = nullptr;
    uint32_t binary_size = 0;  // 0 until a kernel of that name is seen
};

void ceyx_match_entry_code_bytes(void *context, uint32_t kernel_index, const VulkanKernelSource &kernel) {
    (void)kernel_index;
    CeyxEntryCodeBytesSearch *search = (CeyxEntryCodeBytesSearch *)context;
    if (search->binary_size == 0 && strncmp(kernel.name, search->entry_name, kernel.name_bytes) == 0) {
        search->binary_size = kernel.binary_size;
    }
}

// --------------------------------------------------------------------------

}  // namespace

// [CEYX-FORK] Exit release replaces upstream's destructor (halide_vulkan_cleanup).
// The destructor ran during process teardown after the driver could already
// have destroyed its own statics: on the Mali driver (Android 16)
// vkDestroyDevice then aborts with "pthread_mutex_lock called on a destroyed
// mutex" (Halide issue 8497, closed upstream as a driver problem with no
// runtime change). This handler is registered in halide_vulkan_acquire_context
// right after the context (and with it the driver) is created.
//
// WHEN IT RUNS depends on where the runtime is linked:
//   - Linked into an executable, or into an ELF shared library: atexit
//     handlers run at exit(), in reverse order of registration, so this one
//     runs before the driver's teardown.
//   - Linked into a Windows DLL with the static CRT (/MT, the shipped
//     dng_decoder_native): atexit goes into the DLL's own CRT table, which
//     runs at the DLL's DLL_PROCESS_DETACH. The Vulkan driver DLL (Intel
//     igvk64.dll), loaded later, is already detached by then, and
//     vkDestroyDevice fails fast (0xC0000409).
// So this handler is not the release a host can rely on. The host contract
// is the explicit release (raw_ffi_api.h ceyx_native_release_gpu ->
// halide_device_release -> halide_vulkan_device_release), called from the
// host itself, for example with atexit in the executable; this handler then
// finds no context and makes no driver call.
WEAK void halide_vulkan_release_at_exit() {
    if (halide_vulkan_is_initialized()) {
        halide_vulkan_device_release(nullptr);
    }
}

// [CEYX-FORK] note 13. Compile cost key of src/pipeline/gpu_pipeline_precompile.h:
// the SPIR-V binary size of the kernel named entry_name, read with the module
// header reader vk_compile_kernel_module uses (vk_read_module_header). 0 = no
// kernel of that name, or a header that does not fit in module_size.
WEAK size_t ceyx_gpu_precompile_entry_code_bytes(const void *module_source, size_t module_size,
                                                 const char *entry_name) {
    CeyxEntryCodeBytesSearch search;
    search.entry_name = entry_name;
    uint32_t kernel_count = 0;
    if (vk_read_module_header((const char *)module_source, module_size, &kernel_count, ceyx_match_entry_code_bytes,
                              &search) == 0) {
        return 0;
    }
    return search.binary_size;
}

// [CEYX-FORK] note 13. Background side of src/pipeline/gpu_pipeline_precompile.h.
// Creates the compute pipeline of one entry point of a compilation-cache entry
// with exactly the create-info halide_vulkan_run uses for a pipeline without
// dispatch specialization (vk_create_compute_pipeline, no
// VkSpecializationInfo), into the persistent pipeline cache (without it when
// use_pipeline_cache is 0: the driver compiler then runs), and destroys it
// again: no lane keeps it, and each lane's first creation is then a cache hit.
// Return values: CeyxGpuPrecompileCompileResult in gpu_pipeline_precompile.h.
WEAK int ceyx_gpu_precompile_compile_entry(void *module, const char *entry_name, int use_pipeline_cache,
                                           char *error_text, size_t error_capacity) {
    const int compiled = 0, entry_absent = 1, depends_on_dispatch = 2, failed = -1;  // CeyxGpuPrecompileCompileResult
    VulkanCompilationCacheEntry *cache_entry = (VulkanCompilationCacheEntry *)module;
    StackStringStreamPrinter<256> text(nullptr);
    auto report = [&]() {  // the runtime has no snprintf
        size_t length = strlen(text.str());
        length = (length < error_capacity) ? length : error_capacity - 1;
        memcpy(error_text, text.str(), length);
        error_text[length] = '\0';
        return failed;
    };
    // [CEYX-FORK] note 14: creates the entry's shader module at its first use.
    VulkanCompiledShaderModule *shader_module = nullptr;
    uint32_t entry_point_index = 0;
    if (vk_find_entry_point(nullptr, cache_entry, entry_name, &shader_module, &entry_point_index) != halide_error_code_success) {
        text << "creating the shader module of " << entry_name << " failed (expected a valid SPIR-V module)";
        return report();
    }
    if (shader_module == nullptr) {
        return entry_absent;
    }
    const VulkanShaderBinding *binding = shader_module->shader_bindings + entry_point_index;
    if (binding->dispatch_data.local_size_binding.constant_id[0] != 0) {
        return depends_on_dispatch;
    }
    for (uint32_t sm = 0; sm < binding->shared_memory_allocations_count; sm++) {
        if (binding->shared_memory_allocations[sm].constant_id != 0) {
            return depends_on_dispatch;
        }
    }
    VulkanContext ctx(nullptr);
    if (ctx.error != halide_error_code_success) {
        text << "acquiring the Vulkan context returned Halide error " << ctx.error << " (expected 0)";
        return report();
    }
    int error_code = vk_ensure_shared_module_layouts(nullptr, ctx.allocator, shader_module);
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (error_code == halide_error_code_success) {
        error_code = vk_create_compute_pipeline(nullptr, ctx.allocator, entry_name, shader_module->shader_module,
                                                shader_module->pipeline_layout, nullptr, &pipeline,
                                                use_pipeline_cache != 0);
    }
    if (pipeline != VK_NULL_HANDLE) {
        const int destroy_code = vk_destroy_compute_pipeline(nullptr, ctx.allocator, pipeline);
        if (error_code == halide_error_code_success) {
            error_code = destroy_code;
        }
    }
    if (error_code != halide_error_code_success) {
        text << "pipeline creation returned Halide error " << error_code << " (expected 0)";
        return report();
    }
    return compiled;
}

// --------------------------------------------------------------------------

}  // extern "C" linkage

// --------------------------------------------------------------------------

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {

// --------------------------------------------------------------------------

WEAK halide_device_interface_impl_t vulkan_device_interface_impl = {
    halide_use_jit_module,
    halide_release_jit_module,
    halide_vulkan_device_malloc,
    halide_vulkan_device_free,
    halide_vulkan_device_sync,
    halide_vulkan_device_release,
    halide_vulkan_copy_to_host,
    halide_vulkan_copy_to_device,
    halide_vulkan_device_and_host_malloc,
    halide_vulkan_device_and_host_free,
    halide_vulkan_buffer_copy,
    halide_vulkan_device_crop,
    halide_vulkan_device_slice,
    halide_vulkan_device_release_crop,
    halide_vulkan_wrap_vk_buffer,
    halide_vulkan_detach_vk_buffer,
};

WEAK halide_device_interface_t vulkan_device_interface = {
    halide_device_malloc,
    halide_device_free,
    halide_device_sync,
    halide_device_release,
    halide_copy_to_host,
    halide_copy_to_device,
    halide_device_and_host_malloc,
    halide_device_and_host_free,
    halide_buffer_copy,
    halide_device_crop,
    halide_device_slice,
    halide_device_release_crop,
    halide_device_wrap_native,
    halide_device_detach_native,
    halide_vulkan_compute_capability,
    &vulkan_device_interface_impl};

// --------------------------------------------------------------------------

}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide
