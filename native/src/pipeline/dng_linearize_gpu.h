// The DNG Stage 2 linearize step on the GPU opcode chain: linearization
// table, black level (repeat pattern, row and column deltas), white level,
// clamp and active-area crop in one kernel pass, bit-identical to the SDK's
// dng_linearization_info::Linearize (design:
// docs/logs/2026-11-21/phase21-lin/kernel-design.md sections 2-5, 10; kernel
// generators/DngLinearizeGenerator.cpp). The per-plane tables come from the
// SDK's own code (dng_linearization_info::BuildLinearizeTables), so every
// real64 step stays on the host; the kernel repeats only the per-pixel step.
#ifndef DNG_LINEARIZE_GPU_H_
#define DNG_LINEARIZE_GPU_H_

#include <cstdint>
#include <vector>

#include "device_source_upload.h"
#include "dng_opcode_gpu.h"

class dng_host;
class dng_image;
class dng_linearization_info;

// The device Stage 2 of one decode: the raw Stage 1 seed and the chain that
// starts from it. The seed is declared first, so it outlives the chain.
struct DeviceStage2 {
  ceyx::DeviceSourceUpload seed;
  // The chain's first image (the seed upload), kept for harness reports.
  DngDeviceImage seed_image;
  DngDeviceOpcodeChain chain{DngDeviceImage{}};
};

// One upload of the raw Stage 1 image (full bounds, read-only, origin 0) as
// the seed of `stage2.chain`: ttByte widened to uint16 (values unchanged),
// ttShort as uint16, ttLong as uint32 (unconverted), ttFloat as float32.
// `pixel_range` is the SDK's PixelRange() of the Stage 1 image and
// `source_pixel_type` its pixel type. Returns false with a stderr message
// naming the expected and actual pixel type, layout or Halide rc.
bool dng_stage2_seed_upload(const dng_image &stage1, DeviceStage2 &stage2);

// Replaces chain.current() (the image after OpcodeList1, SDK bounds) with its
// linearized active area `info.fActiveArea`: a new buffer of the active-area
// size with origin 0, uint16 for 8/16-bit sources and float32 for 32-bit
// integer and float sources (the SDK's Stage 2 pixel type). The active area
// must lie inside chain.current().bounds (the SDK reads outside the image
// otherwise, undefined); else the call fails and names both rectangles.
// Returns false with a stderr message on failure; SDK exceptions from the
// table build (bad white level) propagate.
bool dng_linearize_gpu_apply(dng_host &host, const dng_linearization_info &info,
                             DngDeviceOpcodeChain &chain);

// Appends the byte length of every table dng_linearize_gpu_apply uploads for
// a `src_type` Stage 1 image of `planes` planes (device memory admission).
// The tables are built exactly as apply builds them, so SDK table errors
// propagate. Returns false with a stderr message on a plane count or table
// shape apply would refuse.
bool dng_linearize_gpu_device_buffer_sizes(dng_host &host, const dng_linearization_info &info,
                                           uint32_t src_type, uint32_t planes,
                                           std::vector<uint64_t> &sizes);

#endif  // DNG_LINEARIZE_GPU_H_
