#ifndef DNG_PIXEL_RANGE_H_
#define DNG_PIXEL_RANGE_H_

#include <cstdint>

// The DNG SDK pixel range of an image: the load scale 1.0f / range and the
// store scale (real32) range of its float steps. One definition for the
// generators (sdk_f32_exact.h) and the host code; no Halide include.
// A 16-bit image.
constexpr uint32_t kSdkPixelRange16 = 65535u;
// An 8-bit image, widened unscaled into the chain's uint16 storage.
constexpr uint32_t kSdkPixelRange8 = 255u;

#endif  // DNG_PIXEL_RANGE_H_
