#include "device_memory_admission.h"

#include <algorithm>
#include <cmath>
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
constexpr uint64_t kIntegerSampleBytes = 2;
// A Bayer mosaic has one sample per pixel and a Stage 3; LinearRaw has none.
constexpr uint32_t kBayerSamplesPerPixel = 1;
constexpr uint64_t kStageThreeChannelCount = 3;
constexpr double kSizingFrameAspectWidth = 3.0;
constexpr double kSizingFrameAspectHeight = 2.0;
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

// One table buffer (a runtime device_malloc, not an arena region) of `bytes`:
// below kRawDeviceArenaAlignmentBytes the driver suballocates it and it holds
// its exact length (measured on Metal: 4, 36, 368, 3920 B buffers report
// those lengths); larger tables round like allocatedBytes. Applied on every
// backend; a backend with a coarser small-buffer granule holds at most
// kRawDeviceArenaAlignmentBytes more per small table than counted.
uint64_t allocatedTableBytes(uint64_t bytes) {
  return bytes < kRawDeviceArenaAlignmentBytes ? bytes : allocatedBytes(bytes);
}

uint64_t alignUp(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

// The frame the advisory slot figure is sized for: a 16-bit Bayer DNG of
// `pixels` on a 3:2 Stage 1 extent (the 24 / 61 / 108 MP classes are 3:2 or
// 4:3), sized by the DNG FOOTPRINT. ponytail: no opcode or render tables
// (about 1 MB per decode); a real file's own figure comes from its probe.
DecodeSampleLayout sizingFrameLayout(uint64_t pixels) {
  DecodeSampleLayout layout;
  layout.dng_header_probed = true;
  layout.samples_per_pixel = kBayerSamplesPerPixel;
  const uint64_t height = std::max<uint64_t>(
      1, static_cast<uint64_t>(std::sqrt(static_cast<double>(pixels) *
                                         kSizingFrameAspectHeight / kSizingFrameAspectWidth)));
  layout.stage1_height = static_cast<uint32_t>(height);
  layout.stage1_width = static_cast<uint32_t>((pixels + height - 1) / height);
  return layout;
}

std::mutex g_admission_mutex;
std::condition_variable g_admission_changed;
uint64_t g_reserved_bytes = 0;

}  // namespace

uint64_t decode_device_footprint_bytes(uint64_t pixels,
                                       const DecodeSampleLayout &layout) {
  const bool discrete = !gpu_capability_record().unified_memory;
  if (!layout.dng_header_probed) {
    uint64_t bytes_per_pixel = kMosaicUploadBytesPerPixel + kStageThreeBytesPerPixel +
                               kDestinationBytesPerPixel;
    if (discrete) bytes_per_pixel += kDiscreteUploadDeviceBytesPerPixel;
    return pixels * bytes_per_pixel;
  }
  // Each device buffer on the extent it is allocated on (DNG FOOTPRINT,
  // device_memory_admission.h).
  if (layout.stage1_width == 0 || layout.stage1_height == 0 || layout.samples_per_pixel == 0) {
    std::fprintf(stderr,
                 "[Admission] DNG footprint: expected the probe's Stage 1 extent "
                 "and samples per pixel, got %ux%u, %u samples (output pixels %llu)\n",
                 layout.stage1_width, layout.stage1_height, layout.samples_per_pixel,
                 static_cast<unsigned long long>(pixels));
    std::abort();
  }
  const uint64_t sample_bytes =
      layout.stage2_is_float32 ? kFloatSampleBytes : kIntegerSampleBytes;
  const uint64_t stage1_pixels = uint64_t{layout.stage1_width} * layout.stage1_height;
  const uint64_t sample_buffer =
      allocatedBytes(sample_bytes * layout.samples_per_pixel * stage1_pixels);
  // Source mosaic and the linearize output, plus the discrete upload region,
  // plus one per opcode chain image on sample storage.
  const uint64_t sample_buffers = (discrete ? 3 : 2) + uint64_t{layout.opcode_sample_buffers};
  uint64_t bytes = sample_buffer * sample_buffers +
                   allocatedBytes(kDestinationBytesPerPixel * pixels);
  if (layout.samples_per_pixel == kBayerSamplesPerPixel) {
    const uint64_t stage3_buffer =
        allocatedBytes(sample_bytes * kStageThreeChannelCount *
                       alignUp(layout.stage1_width, kStageThreeFrameAlign) *
                       alignUp(layout.stage1_height, kStageThreeFrameAlign));
    bytes += stage3_buffer * (1 + uint64_t{layout.opcode_stage3_buffers});
  }
  for (const uint64_t table : layout.table_buffer_sizes) bytes += allocatedTableBytes(table);
  return bytes;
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
      std::max<uint64_t>(1, budget / decode_device_footprint_bytes(px, sizingFrameLayout(px)));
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
