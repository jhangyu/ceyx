#ifndef DNG_OPCODE_GPU_BADPIXELS_INPUT_H_
#define DNG_OPCODE_GPU_BADPIXELS_INPUT_H_

#include <dng_exceptions.h>

#include "dng_opcode_gpu.h"
#include "dng_pixel_range.h"

// The SDK's input check of both bad-pixel opcodes (one plane, ttShort):
// FixBadPixelsConstant::Apply (dng_bad_pixels.cpp:128) and
// FixBadPixelsList::Prepare (:840-855), same error. The SDK image is ttShort
// exactly when the chain stores 16-bit pixels of range 65535 (a widened 8-bit
// seed is ttByte, range 255; 32-bit and float storage are ttLong / ttFloat).
// The callers keep the SDK order: Constant checks before its empty-bounds
// return (:128-138), List only on non-empty bounds (Prepare runs from
// dng_filter_opcode::Apply when the bounds are not empty, dng_opcodes.cpp:545).
inline void dng_opcode_gpu_require_bad_pixel_input(const DngDeviceImage &source) {
  if (source.planes != 1 || source.storage_type != DngStorageType::kUint16 ||
      source.pixel_range != kSdkPixelRange16) {
    ThrowBadFormat();
  }
}

#endif  // DNG_OPCODE_GPU_BADPIXELS_INPUT_H_
