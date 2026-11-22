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
#include <vector>

namespace ceyx {

// Bytes of device memory one decode of `pixels` output pixels holds at once.
//
// DNG FOOTPRINT (layout.dng_header_probed, filled from the file by
// dng_pipeline_probe_output_size). One formula for every DNG sample format
// and every backend: each device buffer the decode holds at its peak, on the
// extent it is allocated on, rounded up to kRawDeviceArenaAlignmentBytes
// (tables too: Metal holds a small table at its exact length, a backend with
// a coarser small-buffer granule may hold the full granule).
// Sample bytes = 4 for a float32 device Stage 2 (float and 32-bit integer
// DNGs), else 2.
//   sample buffers   sample bytes x samples_per_pixel x Stage 1 pixels, for
//                    the source mosaic, the opcode chain buffer the linearize
//                    step writes, the discrete upload region
//                    (gpu_capability_record().unified_memory == false), and
//                    one per opcode chain image on that storage
//                    (opcode_sample_buffers: OpcodeList1/2, and OpcodeList3
//                    of 3-plane LinearRaw);
//   Stage 3 buffers  Bayer only: 3 x sample bytes x the Stage 1 extent
//                    aligned to 8 px, for the fused frame or the Stage 3
//                    output, plus one per OpcodeList3 chain image not fused
//                    into the demosaic (opcode_stage3_buffers);
//   destination      4 B x `pixels` (output pixels);
//   tables           each entry of table_buffer_sizes (render parameter,
//                    linearize, opcode step and fused warp tables).
// A DNG layout without the Stage 1 extent aborts with a message.
//
// DEFAULT FOOTPRINT (no DNG probe: the generic RAW route, which decodes
// 16-bit samples only). Per pixel: mosaic upload
// 2 B + Stage3 interleaved RGB16 6 B + destination RGBA8 4 B, plus 2 B for
// the device-side upload region on the discrete arm. These are the arena
// regions kSourceMosaicRegion, kStageThreeInterleavedRgbRegion,
// kDestinationRgba8Region and kUploadDeviceRegion.
struct DecodeSampleLayout {
  bool dng_header_probed = false;
  bool stage2_is_float32 = false;
  uint32_t samples_per_pixel = 1;
  uint32_t stage1_width = 0;
  uint32_t stage1_height = 0;
  uint32_t opcode_sample_buffers = 0;
  uint32_t opcode_stage3_buffers = 0;
  std::vector<uint64_t> table_buffer_sizes;
};
uint64_t decode_device_footprint_bytes(uint64_t pixels,
                                       const DecodeSampleLayout &layout = {});

// The DNG FOOTPRINT of a 16-bit Bayer DNG of `pixels` on a 3:2 frame: the
// one per-decode figure behind both slot figures shown next to the slot
// setting (decode_effective_slots_for_pixels and
// PipelineConfig::residentBytesPerSlotForPixels).
uint64_t decode_sizing_frame_footprint_bytes(uint64_t pixels);

// Device memory budget in bytes; 0 = unknown (admission never waits).
uint64_t device_memory_admission_budget_bytes();

// min(configured slots, max(1, budget / decode_sizing_frame_footprint_bytes)).
// pixels <= 0 uses the default sizing frame.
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
