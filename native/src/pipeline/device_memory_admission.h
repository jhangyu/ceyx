// device_memory_admission.h -- INTERNAL to the pipeline layer.
//
// Device-memory admission: every decode reserves its device footprint before
// it allocates and WAITS (never fails) while the sum of reservations would
// exceed the device memory budget. A request larger than the whole budget is
// admitted alone, so admission can never deadlock. The user's slot setting is
// never clamped; the effective (memory-limited) parallelism is only reported.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace ceyx {

// Bytes of device memory one decode of `pixels` output pixels holds at once.
// Per pixel: mosaic upload 2 B + Stage3 interleaved RGB16 6 B + destination
// RGBA8 4 B, plus 2 B for the device-side upload region on the discrete arm
// (gpu_capability_record().unified_memory == false). These are the arena
// regions kSourceMosaicRegion, kStageThreeInterleavedRgb16Region,
// kDestinationRgba8Region and kUploadDeviceRegion.
uint64_t decode_device_footprint_bytes(uint64_t pixels);

// Device memory budget in bytes; 0 = unknown (admission never waits).
uint64_t device_memory_admission_budget_bytes();

// min(configured slots, max(1, budget / footprint(pixels))). pixels <= 0 uses
// the default sizing frame.
int32_t decode_effective_slots_for_pixels(int64_t pixels);

// RAII reservation. The constructor blocks while reserved + bytes > budget
// (unless nothing else is reserved).
class DeviceMemoryReservation {
 public:
  explicit DeviceMemoryReservation(uint64_t bytes);
  ~DeviceMemoryReservation();
  DeviceMemoryReservation(const DeviceMemoryReservation &) = delete;
  DeviceMemoryReservation &operator=(const DeviceMemoryReservation &) = delete;

 private:
  uint64_t bytes_;
};

}  // namespace ceyx
