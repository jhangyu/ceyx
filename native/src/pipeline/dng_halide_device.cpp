#include "dng_halide_device.h"
#include "process_environment.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "gpu_capability.h"
#include "gpu_pipeline_precompile.h"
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
#include "vulkan_device_selection.h"
// Not declared in any public Halide v22.1.0 header; both are extern "C"
// WEAK definitions in the Vulkan runtime linked on every Vulkan leg.
extern "C" bool halide_vulkan_is_initialized();
extern "C" int halide_vulkan_release_unused_device_allocations(void *user_context);
// Halide Vulkan runtime fork (native/halide_runtime_fork/vulkan.cpp note 15).
extern "C" int halide_vulkan_set_decode_active(void *user_context, bool active);
#endif
#if defined(CEYX_HALIDE_METAL_BACKEND)
// src/pipeline/metal_pipeline_archive.cpp (the Metal pipeline cache).
extern "C" int dng_metal_pipeline_cache_save(void);
#endif

namespace {

enum class GpuBackend { kMetal, kVulkan, kUnsupported };

GpuBackend resolve_backend() {
    const std::optional<std::string> env_value = ceyx::process_environment_variable("DNG_GPU_BACKEND");
    const char *env = env_value ? env_value->c_str() : nullptr;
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
// child object of a VkDevice must be destroyed before vkDestroyDevice). The
// background pipeline compile stops first: it uses the device until joined.
void release_ceyx_device_objects() {
    ceyx::gpu_pipeline_precompile_stop();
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
        return ceyx::select_vulkan_device_once();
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
    // destroyed. Same registration on every backend. Both are safety nets: in
    // a Windows /MT DLL they run at DLL unload, after the Vulkan driver is
    // gone, so the host calls ceyx_native_release_gpu itself (raw_ffi_api.h).
    static std::once_flag exit_release_registered;
    std::call_once(exit_release_registered, [] { std::atexit(release_ceyx_device_objects); });
    // Background compile of the pipelines this device used before
    // (gpu_pipeline_precompile.h); no effect while this device lifetime runs.
    ceyx::gpu_pipeline_precompile_start();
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

// Declared in gpu_capability.h. Same body on every backend: the adapter only
// supplied the device numbers in the record.
int gpu_binding_limits(GpuBindingLimits *out) {
    const GpuCapabilityRecord record = gpu_capability_record();
    if (!record.device_selected || record.device_max_binding_bytes == 0 ||
        record.binding_offset_alignment_bytes == 0) {
        return -1;
    }
    uint64_t limit = record.device_max_binding_bytes;
    const std::optional<std::string> env_value = ceyx::process_environment_variable("CEYX_GPU_BINDING_LIMIT_BYTES");
    const char *env = env_value ? env_value->c_str() : nullptr;
    if (env != nullptr) {
        char *end = nullptr;
        const unsigned long long value = std::strtoull(env, &end, 10);
        if (env[0] < '0' || env[0] > '9' || end == env || *end != '\0' || value == 0) {
            std::fprintf(stderr,
                         "gpu_binding_limits: CEYX_GPU_BINDING_LIMIT_BYTES=\"%s\" is not a "
                         "positive decimal byte count (expected e.g. 67108864)\n",
                         env);
            return -2;
        }
        if (value < limit) limit = value;
    }
    out->max_binding_bytes = limit;
    out->offset_alignment_bytes = record.binding_offset_alignment_bytes;
    return 0;
}

}  // namespace ceyx

namespace {

// The backend's live answer of device bytes in use. Returns false when the
// backend cannot report usage (no device, or Vulkan without
// VK_EXT_memory_budget).
bool read_device_memory_now(uint64_t *used_bytes) {
    switch (cached_backend()) {
#if defined(__APPLE__)
    case GpuBackend::kMetal:
        return ceyx::metal_device_allocated_bytes(used_bytes);
#endif
#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    case GpuBackend::kVulkan:
        return ceyx::query_vulkan_device_local_memory(used_bytes);
#endif
    default:
        return false;
    }
}

}  // namespace

extern "C" CEYX_FFI_EXPORT int32_t ceyx_debug_gpu_device_allocated_bytes(uint64_t *out) {
    if (out == nullptr || !ceyx::gpu_capability_record().device_selected) return -1;
    return read_device_memory_now(out) ? 0 : -1;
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
        // Halide's Metal runtime keeps no allocation pool:
        // halide_metal_device_free releases the MTLBuffer at once (verified in
        // the Halide v21 and v22.1.0 Metal runtime sources).
        return DngDeviceReleaseResult::kReleased;
    }
}

void dng_halide_set_decode_active(bool active) {
    switch (cached_backend()) {
#if defined(__ANDROID__) || defined(_WIN32) || defined(__linux__)
    case GpuBackend::kVulkan:
        // Keeps one empty pool block per memory kind while active; inactive
        // frees them all (halide_runtime_fork/vulkan_memory.h note 11).
        // Called from a slot release (no caller to return to), so a failure is reported here.
        if (const int rc = halide_vulkan_set_decode_active(nullptr, active); rc != 0) {
            std::fprintf(stderr, "dng_halide_set_decode_active(%d): releasing the empty Vulkan pool "
                                 "blocks returned %d (expected 0)\n", active ? 1 : 0, rc);
        }
        return;
#endif
    default:
        // Halide's Metal runtime frees at device_free; it has no pool to keep.
        return;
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
