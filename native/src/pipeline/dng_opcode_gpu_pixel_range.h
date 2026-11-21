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

// Plane counts the opcode kernel families are built for: archive `<name>` (3-D
// interleaved) and `<name>_p1` (2-D).
constexpr uint32_t kOpcodeRgbPlanes = 3;
constexpr uint32_t kOpcodeMosaicPlanes = 1;

// Wrapper argument checks shared by the opcode families. Each reports the
// refusal on stderr, naming the opcode, the expected and the actual value.
bool dng_opcode_gpu_planes_supported(const char *opcode_name, uint32_t planes);

// dng_opcode_gpu_u16_to_f32 for a wrapper: nullptr after the report.
const uint32_t *dng_opcode_gpu_u16_to_f32_checked(const char *opcode_name, uint32_t pixel_range);

#endif  // CEYX_DNG_OPCODE_GPU_PIXEL_RANGE_H
