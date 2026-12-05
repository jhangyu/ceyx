#pragma once

#include <cstdint>

#include "HalideRuntime.h"

// Platform-adaptive GPU device interface for Halide AOT kernels.
// Returns Metal on Apple, Vulkan on Android, nullptr on unsupported.
const halide_device_interface_t* dng_halide_gpu_device_interface();

// Returns true if this platform has a GPU backend AND a usable device was
// selected (dng_halide_select_gpu_device). Decode path only: it selects the
// process device on first use.
bool dng_halide_gpu_available();

// Selects the process GPU device once, through the shared selector, and
// publishes the GPU capability record (gpu_capability.h). Runs
// before the Halide runtime creates its device context. Returns false when no
// usable device exists. Later calls return the first call's answer.
bool dng_halide_select_gpu_device();

// Returns backend name string for logging: "metal", "vulkan", or "unsupported".
const char* dng_halide_gpu_backend_name();

// Result of one idle device-memory release pass. Same meaning on every backend
// (PARITY.md clause 1):
//   kReleased              the backend's unused device memory was handed back;
//   kSkippedUninitialized  no GPU runtime state exists in this process, so there
//                          was nothing to release -- and nothing was created;
//   kError                 the backend reported a failure (nothing is retried).
enum class DngDeviceReleaseResult : int32_t {
    kReleased = 0,
    kSkippedUninitialized = 1,
    kError = 2,
};

// Step 3 of ceyx_native_idle_shrink. The caller guarantees decode quiescence
// (raw_ffi_api.h clause (e)). Never creates a GPU instance or device.
DngDeviceReleaseResult dng_halide_release_unused_device_memory();

// Decode-queue state from the decode slot pool (decode_context.h): true when
// the first decode starts waiting for a slot, false when the last one
// finishes. Vulkan keeps one empty pool block per memory kind while true and
// frees every empty block on false; Metal frees at device_free and ignores it.
// Never creates a GPU instance or device.
void dng_halide_set_decode_active(bool active);

// Destroys this process's GPU device context (ceyx_native_release_gpu, the
// contract is in raw_ffi_api.h), after releasing the arena lanes and the
// parameter cache that live on it. Same call on every backend; a no-op that
// creates nothing when no context exists.
void dng_halide_release_device();
