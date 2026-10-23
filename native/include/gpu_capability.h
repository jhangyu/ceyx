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
//     creation (Metal: dng_metal_context.cpp; Vulkan: dng_halide_device.cpp).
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
  // API (Metal shared storage; Vulkan HOST_VISIBLE | HOST_COHERENT type).
  bool can_allocate_gpu_visible_host_memory = false;
  bool removable = false;
  GpuDeviceType device_type = GpuDeviceType::kOther;
  // Bytes this process should keep resident on the device: Metal
  // recommendedMaxWorkingSetSize; Vulkan VK_EXT_memory_budget heapBudget of
  // the largest device-local heap, else that heap's size. 0 = unknown.
  uint64_t device_memory_budget_bytes = 0;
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

// In-process form of CEYX_GPU_MEMORY_MODEL for a test binary that cannot
// re-exec with another environment. Re-resolves the effective unified_memory
// field only; never re-selects the device and never prints a second line.
void set_gpu_memory_model_override_for_testing(GpuMemoryModelOverride override_state);

// Bytes this process may use on the device RIGHT NOW. Vulkan: heapBudget of the
// largest device-local heap, re-queried (VK_EXT_memory_budget). Metal, and
// Vulkan without that extension: the record's device_memory_budget_bytes.
// 0 = unknown or no device.
uint64_t gpu_device_memory_budget_bytes_now();

}  // namespace ceyx

// Bytes the process holds on the selected GPU device. Metal:
// MTLDevice.currentAllocatedSize. Vulkan: sum of VK_EXT_memory_budget heapUsage
// over the device-local heaps. Selects the device first when no decode has.
// Returns 0 and writes *out, or -1 when no adapter can answer (no usable GPU,
// or Vulkan without VK_EXT_memory_budget).
extern "C" CEYX_FFI_EXPORT int32_t ceyx_debug_gpu_device_allocated_bytes(uint64_t *out);

#endif  // CEYX_GPU_CAPABILITY_H
