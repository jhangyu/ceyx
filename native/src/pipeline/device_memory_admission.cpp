#include "device_memory_admission.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "dng_pipeline.h"
#include "dng_pipeline_config.h"
#include "gpu_capability.h"
#include "raw_persistent_device_arena.h"

namespace ceyx {

namespace {

constexpr uint64_t kMosaicUploadBytesPerPixel = 2;
constexpr uint64_t kStageThreeBytesPerPixel = 6;
constexpr uint64_t kDestinationBytesPerPixel = 4;
constexpr uint64_t kDiscreteUploadDeviceBytesPerPixel = 2;

constexpr uint64_t kFloatSampleBytes = 4;
constexpr uint64_t kStageThreeChannelCount = 3;
// The kernels reading a demosaiced frame materialize it with
// align_bounds(x/y, 8, 0) (dng_warp_halide.cpp kDemosaicWarpFrameAlign).
constexpr uint64_t kStageThreeFrameAlign = 8;

// One device buffer of `bytes` as the allocator holds it: rounded up to the
// arena / host-memory alignment (raw_persistent_device_arena.h
// kRawDeviceArenaAlignmentBytes, gpu_host_memory.cpp round_up_to_alignment).
// Applied to every buffer on every backend; the device-only buffers' rounding
// was measured on Metal only, and a finer granule elsewhere over-counts.
uint64_t allocatedBytes(uint64_t bytes) {
  const uint64_t alignment = kRawDeviceArenaAlignmentBytes;
  return (bytes + alignment - 1) / alignment * alignment;
}

uint64_t alignUp(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

std::mutex g_admission_mutex;
std::condition_variable g_admission_changed;
uint64_t g_reserved_bytes = 0;

}  // namespace

uint64_t decode_device_footprint_bytes(uint64_t pixels,
                                       const DecodeSampleLayout &layout) {
  const bool discrete = !gpu_capability_record().unified_memory;
  uint64_t bytes_per_pixel = 0;
  if (layout.stage2_is_float32) {
    // Each device buffer on the extent it is allocated on (FLOAT FOOTPRINT,
    // device_memory_admission.h).
    if (layout.stage1_width == 0 || layout.stage1_height == 0 || layout.samples_per_pixel == 0) {
      std::fprintf(stderr,
                   "[Admission] float32 Stage 2 footprint: expected the probe's Stage 1 extent "
                   "and samples per pixel, got %ux%u, %u samples (output pixels %llu)\n",
                   layout.stage1_width, layout.stage1_height, layout.samples_per_pixel,
                   static_cast<unsigned long long>(pixels));
      std::abort();
    }
    const uint64_t stage1_pixels = uint64_t{layout.stage1_width} * layout.stage1_height;
    const uint64_t sample_buffer =
        allocatedBytes(kFloatSampleBytes * layout.samples_per_pixel * stage1_pixels);
    const uint64_t stage3_buffer =
        allocatedBytes(kFloatSampleBytes * kStageThreeChannelCount *
                       alignUp(layout.stage1_width, kStageThreeFrameAlign) *
                       alignUp(layout.stage1_height, kStageThreeFrameAlign));
    // Source mosaic and the linearize output, plus the discrete upload region,
    // plus one per allocating opcode step on sample storage.
    const uint64_t sample_buffers = (discrete ? 3 : 2) + uint64_t{layout.opcode_sample_buffers};
    uint64_t bytes = sample_buffer * sample_buffers +
                     stage3_buffer * (1 + uint64_t{layout.opcode_stage3_buffers}) +
                     allocatedBytes(kDestinationBytesPerPixel * pixels);
    for (const uint64_t table : layout.table_buffer_sizes) bytes += allocatedBytes(table);
    return bytes;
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
