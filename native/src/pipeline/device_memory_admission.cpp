#include "device_memory_admission.h"

#include <algorithm>

#include "ceyx_ffi_export.h"
#include "decode_context.h"
#include "dng_pipeline.h"
#include "dng_pipeline_config.h"
#include "gpu_capability.h"

namespace ceyx {

namespace {

constexpr uint64_t kMosaicUploadBytesPerPixel = 2;
constexpr uint64_t kStageThreeBytesPerPixel = 6;
constexpr uint64_t kDestinationBytesPerPixel = 4;
constexpr uint64_t kDiscreteUploadDeviceBytesPerPixel = 2;

std::mutex g_admission_mutex;
std::condition_variable g_admission_changed;
uint64_t g_reserved_bytes = 0;
uint64_t g_active_reservations = 0;
uint64_t g_reservation_high_water = 0;
uint64_t g_budget_override_bytes = 0;  // 0 = none; set by the debug entry only

}  // namespace

uint64_t decode_device_footprint_bytes(uint64_t pixels) {
  uint64_t bytes_per_pixel = kMosaicUploadBytesPerPixel +
                             kStageThreeBytesPerPixel +
                             kDestinationBytesPerPixel;
  if (!gpu_capability_record().unified_memory) {
    bytes_per_pixel += kDiscreteUploadDeviceBytesPerPixel;
  }
  return pixels * bytes_per_pixel;
}

uint64_t device_memory_admission_budget_bytes() {
  {
    std::lock_guard<std::mutex> lock(g_admission_mutex);
    if (g_budget_override_bytes != 0) return g_budget_override_bytes;
  }
  // The one call site that reads the budget. ponytail: the record value is
  // fixed at device creation, the live re-query gpu_device_memory_budget_bytes_now()
  // replaces this line once the capability gates land.
  return gpu_capability_record().device_memory_budget_bytes;
}

int32_t decode_effective_slots_for_pixels(int64_t pixels) {
  const uint64_t px = pixels <= 0 ? PipelineConfig::kDecodeDefaultSizingPixels
                                  : static_cast<uint64_t>(pixels);
  const int64_t configured = static_cast<int64_t>(dng_decode_slot_count());
  const uint64_t budget = device_memory_admission_budget_bytes();
  if (budget == 0) return static_cast<int32_t>(configured);
  const uint64_t fit =
      std::max<uint64_t>(1, budget / decode_device_footprint_bytes(px));
  return static_cast<int32_t>(
      std::min<uint64_t>(static_cast<uint64_t>(configured), fit));
}

DeviceMemoryReservation::DeviceMemoryReservation(uint64_t bytes)
    : bytes_(bytes) {
  const uint64_t budget = device_memory_admission_budget_bytes();
  std::unique_lock<std::mutex> lock(g_admission_mutex);
  // Unknown budget never waits. An oversized request waits only for an empty
  // device, so it runs alone and cannot deadlock.
  g_admission_changed.wait(lock, [&] {
    return budget == 0 || g_reserved_bytes == 0 ||
           g_reserved_bytes + bytes_ <= budget;
  });
  g_reserved_bytes += bytes_;
  ++g_active_reservations;
  g_reservation_high_water =
      std::max(g_reservation_high_water, g_active_reservations);
}

DeviceMemoryReservation::~DeviceMemoryReservation() {
  {
    std::lock_guard<std::mutex> lock(g_admission_mutex);
    g_reserved_bytes -= bytes_;
    --g_active_reservations;
  }
  g_admission_changed.notify_all();
}

}  // namespace ceyx

// Probe surface (not Dart-visible): in-process budget override and the
// admission high-water marks. override_bytes 0 clears the override.
extern "C" CEYX_FFI_EXPORT void ceyx_debug_set_device_memory_budget_override(
    uint64_t override_bytes) {
  {
    std::lock_guard<std::mutex> lock(ceyx::g_admission_mutex);
    ceyx::g_budget_override_bytes = override_bytes;
  }
  ceyx::g_admission_changed.notify_all();
}

extern "C" CEYX_FFI_EXPORT void ceyx_debug_decode_admission_high_water(
    uint64_t *reservations_out, uint64_t *slots_out) {
  if (reservations_out) {
    std::lock_guard<std::mutex> lock(ceyx::g_admission_mutex);
    *reservations_out = ceyx::g_reservation_high_water;
  }
  if (slots_out) {
    *slots_out = static_cast<uint64_t>(decodeSlotPool().high_water_in_flight());
  }
}
