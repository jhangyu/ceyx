#include "device_memory_admission.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "dng_pipeline.h"
#include "dng_pipeline_config.h"
#include "gpu_capability.h"

namespace ceyx {

namespace {

constexpr uint64_t kMosaicUploadBytesPerPixel = 2;
constexpr uint64_t kStageThreeBytesPerPixel = 6;
constexpr uint64_t kDestinationBytesPerPixel = 4;
constexpr uint64_t kDiscreteUploadDeviceBytesPerPixel = 2;

constexpr uint64_t kFloatSampleBytes = 4;
// Source mosaic region plus opcode chain slot: both sized per sample.
constexpr uint64_t kFloatSampleRegionCount = 2;
constexpr uint64_t kFloatStageThreeBytesPerPixel = 12;
constexpr uint64_t kFloatDiscreteUploadDeviceBytesPerPixel = 4;

std::mutex g_admission_mutex;
std::condition_variable g_admission_changed;
uint64_t g_reserved_bytes = 0;

}  // namespace

uint64_t decode_device_footprint_bytes(uint64_t pixels,
                                       const DecodeSampleLayout &layout) {
  const bool discrete = !gpu_capability_record().unified_memory;
  uint64_t bytes_per_pixel = 0;
  if (layout.stage2_is_float32) {
    // Every float term is counted at the Stage 1 extent, which sizes the
    // mosaic, the opcode chain slot and the Stage 3 frame; the destination
    // (output extent, never larger) is counted there too, and that over-count
    // is the margin for frame alignment, page rounding and parameter tables.
    if (layout.stage1_pixels == 0) {
      std::fprintf(stderr,
                   "[Admission] float32 Stage 2 footprint: expected the Stage 1 pixel count "
                   "from the probe, got 0 (output pixels %llu)\n",
                   static_cast<unsigned long long>(pixels));
      std::abort();
    }
    bytes_per_pixel = kFloatSampleRegionCount * kFloatSampleBytes *
                          layout.samples_per_pixel +
                      kFloatStageThreeBytesPerPixel + kDestinationBytesPerPixel;
    if (discrete) bytes_per_pixel += kFloatDiscreteUploadDeviceBytesPerPixel;
    return layout.stage1_pixels * bytes_per_pixel;
  } else {
    bytes_per_pixel = kMosaicUploadBytesPerPixel + kStageThreeBytesPerPixel +
                      kDestinationBytesPerPixel;
    if (discrete) bytes_per_pixel += kDiscreteUploadDeviceBytesPerPixel;
  }
  return pixels * bytes_per_pixel;
}

uint64_t device_memory_admission_budget_bytes() {
  // Fixed at device creation. gpu_capability_record() reads it under the
  // record's own lock (gpu_capability.cpp state_lock()).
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
}

DeviceMemoryReservation::~DeviceMemoryReservation() {
  {
    std::lock_guard<std::mutex> lock(g_admission_mutex);
    g_reserved_bytes -= bytes_;
  }
  g_admission_changed.notify_all();
}

}  // namespace ceyx
