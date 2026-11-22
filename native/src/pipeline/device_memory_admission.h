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
// regions kSourceMosaicRegion, kStageThreeInterleavedRgbRegion,
// kDestinationRgba8Region and kUploadDeviceRegion.
//
// Float32 device Stage 2 (float and 32-bit integer DNG): the source mosaic and the opcode
// chain slot hold 4 B per sample, Stage3 holds float RGB 12 B, destination
// 4 B, discrete upload region 4 B. Per pixel:
// 2 * 4 * samples_per_pixel + 12 + 4 (+ 4 discrete), times `stage1_pixels`
// (the Stage 1 extent, which sizes those buffers; `pixels` is not used, and a
// float layout without stage1_pixels aborts with a message). The default
// layout is the integer figure above, unchanged.
struct DecodeSampleLayout {
  bool stage2_is_float32 = false;
  uint32_t samples_per_pixel = 1;
  uint64_t stage1_pixels = 0;
};
uint64_t decode_device_footprint_bytes(uint64_t pixels,
                                       const DecodeSampleLayout &layout = {});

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
