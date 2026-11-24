// gpu_capability.h — the one GPU capability record per process, and the one
// device selector every backend (Metal, Vulkan) uses.
//
// WHY: residency decisions (keep a buffer in host-visible memory, or copy it to
// device-local memory) must follow MEASURED hardware capability, never a
// platform guard. This record is the single source of truth for "does the GPU
// share memory with the CPU?", "can the GPU read host-visible memory?", "how
// much device memory should a process use?" and "which kind of device is it?".
// Every backend fills it the same way and every consumer reads it the same way.
//
// LIFECYCLE
//   * The backend adapter enumerates devices, asks select_gpu_device() for the
//     pick, and calls publish_gpu_capability_record() exactly once, at device
//     creation (Metal: dng_metal_context.cpp; Vulkan: vulkan_device_selection.cpp).
//   * publish resolves the memory-model override, stores the record and prints
//     the one `gpu|ev=capability|...` stderr line (unconditional: gates grep it).
//   * gpu_capability_record() is the decode-path accessor: it selects the device
//     first when that has not happened yet (dng_halide_select_gpu_device()).
//
// MEMORY-MODEL OVERRIDE: env CEYX_GPU_MEMORY_MODEL=discrete makes the record
// report non-unified memory on any host and any backend, so the discrete-GPU
// arm runs on unified hardware (test vehicle). Read once, at publish time.
// Any other value is ignored. There is no "force unified": on a real discrete
// device the host pointer is not the device pointer, so that would be unsafe.
//
// DEVICE PREFERENCE: prefer integrated (default) or prefer discrete. Settable
// until the selector has run; after that it is frozen for the process (one
// device per process).
//
// The state lives in src/pipeline/gpu_capability.cpp (one definition in the
// shipped library), so a test executable linked against the library sets the
// SAME override the decode path reads.

#ifndef CEYX_GPU_CAPABILITY_H
#define CEYX_GPU_CAPABILITY_H

#include <cstdint>

#include "ceyx_ffi_export.h"

namespace ceyx {

// Values are stable: they are reported through debug FFI and logs.
enum class GpuDeviceType : int32_t {
  kOther = 0,       // CPU, virtual or unknown device: never selected
  kIntegrated = 1,  // shares memory with the CPU
  kDiscrete = 2,    // has its own device memory
};

// Values are the FFI values of ceyx_gpu_set_device_preference().
enum class GpuDevicePreference : int32_t {
  kPreferIntegrated = 0,
  kPreferDiscrete = 1,
};

// Set by CEYX_GPU_MEMORY_MODEL=discrete; kForcedDiscrete clears unified_memory.
enum class GpuMemoryModelOverride : int32_t {
  kNone = 0,
  kForcedDiscrete = 1,
};

struct GpuCapabilityRecord {
  // false until a backend adapter has published the record.
  bool device_selected = false;
  // EFFECTIVE unified-memory answer: the device's own answer AND the override
  // resolved. Every residency decision reads this field and only this field.
  bool unified_memory = false;
  // What the device itself reported, override-independent. Logs only.
  bool device_reports_unified_memory = false;
  // The device can read and write host-visible memory allocated through its
  // API (Metal shared storage; Vulkan HOST_VISIBLE type).
  bool can_allocate_gpu_visible_host_memory = false;
  bool removable = false;
  GpuDeviceType device_type = GpuDeviceType::kOther;
  // Bytes this process should keep resident on the device: Metal
  // recommendedMaxWorkingSetSize; Vulkan VK_EXT_memory_budget heapBudget of
  // the largest device-local heap, else that heap's size. 0 = unknown.
  uint64_t device_memory_budget_bytes = 0;
  // Largest byte span one GPU dispatch may address in one storage buffer:
  // Vulkan VkPhysicalDeviceLimits::maxStorageBufferRange; Metal
  // MTLDevice.maxBufferLength. 0 = unknown. Read through gpu_binding_limits().
  uint64_t device_max_binding_bytes = 0;
  // Required alignment of a storage-buffer binding offset: Vulkan
  // minStorageBufferOffsetAlignment; Metal 64 (see dng_metal_context.cpp).
  uint64_t binding_offset_alignment_bytes = 0;
  int32_t devices_enumerated = 0;
  GpuDevicePreference preference = GpuDevicePreference::kPreferIntegrated;
  GpuMemoryModelOverride memory_model_override = GpuMemoryModelOverride::kNone;
  const char *api = "none";  // static string: "metal" or "vulkan"
  char device_name[256] = {};
  // Vulkan VkPhysicalDeviceIDProperties::deviceUUID: the identity the Halide
  // runtime is told to open. Metal has no equivalent (valid=false).
  bool device_uuid_valid = false;
  uint8_t device_uuid[16] = {};
};

// One enumerated device, as the selector sees it.
struct GpuDeviceCandidate {
  GpuDeviceType device_type = GpuDeviceType::kOther;
  bool removable = false;
  bool has_compute = false;
};

// THE selection policy, shared by every backend. Pure function.
//   1. Skip removable devices, devices without compute, and kOther devices.
//   2. Return the first device of the preferred type.
//   3. Else the first remaining device. -1 when none remains.
inline int select_gpu_device(const GpuDeviceCandidate *candidates, int count,
                             GpuDevicePreference preference) {
  const GpuDeviceType preferred_type =
      preference == GpuDevicePreference::kPreferDiscrete
          ? GpuDeviceType::kDiscrete
          : GpuDeviceType::kIntegrated;
  int first_usable = -1;
  for (int index = 0; index < count; ++index) {
    const GpuDeviceCandidate &candidate = candidates[index];
    if (candidate.removable || !candidate.has_compute ||
        candidate.device_type == GpuDeviceType::kOther) {
      continue;
    }
    if (candidate.device_type == preferred_type) return index;
    if (first_usable < 0) first_usable = index;
  }
  return first_usable;
}

// Requested device class. Returns 0 when applied, -1 when the selector has
// already run (the process device is fixed; nothing changes).
int set_gpu_device_preference(GpuDevicePreference preference);

// Called by a backend adapter when it starts selecting. Freezes the preference.
GpuDevicePreference begin_gpu_device_selection();

// Called once by the backend adapter that created the device. `record` holds
// the adapter's raw facts (device_reports_unified_memory, type, budget, ...).
// A second call is ignored.
void publish_gpu_capability_record(const GpuCapabilityRecord &record);

// Observational: never selects a device. device_selected is false before the
// first decode has selected one.
GpuCapabilityRecord gpu_capability_record_snapshot();

// Decode-path accessor: selects the process device first when no decode has
// done so yet, so a lane's first decode never sees a "not selected yet" answer.
// Returns a record with device_selected=false only when no usable GPU exists.
GpuCapabilityRecord gpu_capability_record();

// The storage-buffer binding limits every GPU dispatch is checked against.
struct GpuBindingLimits {
  // min(device_max_binding_bytes, CEYX_GPU_BINDING_LIMIT_BYTES when set).
  uint64_t max_binding_bytes = 0;
  uint64_t offset_alignment_bytes = 0;
};

// THE binding-limit query, one function for every backend (each backend
// adapter only supplies its device values in the capability record). Selects
// the device first when no decode has. CEYX_GPU_BINDING_LIMIT_BYTES (a
// positive decimal byte count) lowers the limit, never raises it; it is read
// on every call. Returns 0 and fills *out; -1 when no usable GPU exists or the
// device reported no limit; -2 when CEYX_GPU_BINDING_LIMIT_BYTES is set but is
// not a positive decimal integer (message on stderr).
int gpu_binding_limits(GpuBindingLimits *out);

}  // namespace ceyx

// Bytes the process holds on the selected GPU device. Metal:
// MTLDevice.currentAllocatedSize. Vulkan: sum of VK_EXT_memory_budget heapUsage
// over the device-local heaps. Selects the device first when no decode has.
// Returns 0 and writes *out, or -1 when no adapter can answer (no usable GPU,
// or Vulkan without VK_EXT_memory_budget).
extern "C" CEYX_FFI_EXPORT int32_t ceyx_debug_gpu_device_allocated_bytes(uint64_t *out);

// DEVICE LOSS: once the GPU device is lost it stays lost for the process.
// After a device loss (a GPU reset) a driver may report later fences and events
// as signalled without running the work, so a decode would return success over
// an unwritten buffer. Every backend marks the loss where it observes it
// (Vulkan: any VK_ERROR_DEVICE_LOST in the runtime fork or the display surface;
// Metal: a command buffer that fails with MTLCommandBufferErrorDeviceRemoved),
// and every GPU submit and every decode fails while it is set
// (kCeyxErrGpuDeviceLost, ceyx_decode_into.h). C linkage so the freestanding
// Vulkan runtime fork can call them. The first mark prints one stderr line
// `gpu|ev=device_lost|source=<source>`.
extern "C" CEYX_FFI_EXPORT void ceyx_gpu_device_mark_lost(const char *source);
extern "C" CEYX_FFI_EXPORT bool ceyx_gpu_device_is_lost();

#endif  // CEYX_GPU_CAPABILITY_H
