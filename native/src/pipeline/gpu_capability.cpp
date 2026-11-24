// gpu_capability.cpp — state of the process GPU capability record. The contract
// is in gpu_capability.h; the backend adapters that fill the record are in
// dng_metal_context.cpp (Metal) and vulkan_device_selection.cpp (Vulkan). The
// decode-path accessor gpu_capability_record() lives in dng_halide_device.cpp,
// beside the device selection it triggers, so this TU depends on nothing and
// links into any target that compiles a backend adapter.

#include "gpu_capability.h"

#include "process_environment.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace ceyx {
namespace {

// Leaked on purpose, same reason as dng_metal_context.cpp's pool_lock():
// Halide teardown can run from static destructors after a function-local
// mutex would have been destroyed.
std::mutex &state_lock() {
  static std::mutex *lock = new std::mutex();
  return *lock;
}

struct State {
  GpuCapabilityRecord record;
  GpuDevicePreference preference = GpuDevicePreference::kPreferIntegrated;
  bool selection_started = false;
  GpuMemoryModelOverride override_state = GpuMemoryModelOverride::kNone;
};

State &state() {  // state_lock()
  static State *instance = new State();
  return *instance;
}

GpuMemoryModelOverride read_override_from_environment() {
  const std::optional<std::string> value_value = ceyx::process_environment_variable("CEYX_GPU_MEMORY_MODEL");
  const char *value = value_value ? value_value->c_str() : nullptr;
  if (value != nullptr && std::strcmp(value, "discrete") == 0) {
    return GpuMemoryModelOverride::kForcedDiscrete;
  }
  return GpuMemoryModelOverride::kNone;
}

void resolve_effective_locked(State &current) {
  current.record.memory_model_override = current.override_state;
  current.record.unified_memory =
      current.record.device_reports_unified_memory &&
      current.override_state != GpuMemoryModelOverride::kForcedDiscrete;
}

const char *device_type_name(GpuDeviceType type) {
  switch (type) {
    case GpuDeviceType::kIntegrated: return "integrated";
    case GpuDeviceType::kDiscrete: return "discrete";
    case GpuDeviceType::kOther: break;
  }
  return "other";
}

}  // namespace

int set_gpu_device_preference(GpuDevicePreference preference) {
  std::lock_guard<std::mutex> guard(state_lock());
  State &current = state();
  if (current.selection_started) return -1;
  current.preference = preference;
  return 0;
}

GpuDevicePreference begin_gpu_device_selection() {
  std::lock_guard<std::mutex> guard(state_lock());
  State &current = state();
  current.selection_started = true;
  return current.preference;
}

void publish_gpu_capability_record(const GpuCapabilityRecord &record) {
  std::lock_guard<std::mutex> guard(state_lock());
  State &current = state();
  if (current.record.device_selected) return;
  current.record = record;
  current.record.device_selected = true;
  current.record.preference = current.preference;
  current.override_state = read_override_from_environment();
  resolve_effective_locked(current);

  const GpuCapabilityRecord &published = current.record;
  char uuid_text[33] = "none";
  if (published.device_uuid_valid) {
    for (int byte = 0; byte < 16; ++byte) {
      std::snprintf(uuid_text + byte * 2, 3, "%02x", published.device_uuid[byte]);
    }
  }
  std::fprintf(
      stderr,
      "gpu|ev=capability|api=%s|device=%s|uuid=%s|type=%s|unified_memory=%d|"
      "device_reports_unified_memory=%d|gpu_visible_host_memory=%d|"
      "budget_bytes=%llu|removable=%d|devices=%d|preference=%s|"
      "override=%s\n",
      published.api, published.device_name[0] ? published.device_name : "unknown",
      uuid_text,
      device_type_name(published.device_type), published.unified_memory ? 1 : 0,
      published.device_reports_unified_memory ? 1 : 0,
      published.can_allocate_gpu_visible_host_memory ? 1 : 0,
      static_cast<unsigned long long>(published.device_memory_budget_bytes),
      published.removable ? 1 : 0, published.devices_enumerated,
      published.preference == GpuDevicePreference::kPreferDiscrete ? "discrete"
                                                                   : "integrated",
      published.memory_model_override == GpuMemoryModelOverride::kForcedDiscrete
          ? "discrete"
          : "none");
  std::fflush(stderr);
}

GpuCapabilityRecord gpu_capability_record_snapshot() {
  std::lock_guard<std::mutex> guard(state_lock());
  return state().record;
}

}  // namespace ceyx

namespace {
std::atomic<bool> g_gpu_device_lost{false};
}  // namespace

extern "C" CEYX_FFI_EXPORT void ceyx_gpu_device_mark_lost(const char *source) {
  if (!g_gpu_device_lost.exchange(true)) {
    std::fprintf(stderr, "gpu|ev=device_lost|source=%s\n", source);
    std::fflush(stderr);
  }
}

extern "C" CEYX_FFI_EXPORT bool ceyx_gpu_device_is_lost() {
  return g_gpu_device_lost.load();
}
