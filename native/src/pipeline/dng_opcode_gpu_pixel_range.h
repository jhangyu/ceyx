#ifndef CEYX_DNG_OPCODE_GPU_PIXEL_RANGE_H
#define CEYX_DNG_OPCODE_GPU_PIXEL_RANGE_H

#include <cstdint>

// Pixel ranges a float-math opcode kernel is built for: 16-bit images (65535)
// and widened 8-bit images (255, DngDeviceImage::pixel_range). The kernels'
// store uses the range (generators f32_to_u16_sdk_store_range) and the host
// supplies the SDK load table 1.0f / range for it.
constexpr uint32_t kOpcodePixelRange16 = 65535;
constexpr uint32_t kOpcodePixelRange8 = 255;
constexpr uint32_t kOpcodeConversionEntries = 65536;

// The SDK's uint16 -> float load (DoCopyArea16_R32 with `pixel_range`) of every
// value 0..65535, as float bits. Built once per range, never changes. Returns
// nullptr for a range no archive is built for (caller reports and fails).
const uint32_t *dng_opcode_gpu_u16_to_f32(uint32_t pixel_range);

#endif  // CEYX_DNG_OPCODE_GPU_PIXEL_RANGE_H
