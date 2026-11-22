// FixVignetteRadial on the GPU opcode chain (OL3_GPU_DESIGN.md 3.2; kernel
// generators/DngOpcodeVignetteGenerator.cpp). The SDK's own Prepare computes the
// Q32 origin/step and the 16-bit gain table; the kernel reproduces the SDK's
// mask and apply arithmetic bit for bit. This file does integer work only.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <dng_host.h>
#include <dng_lens_correction.h>
#include <dng_negative.h>

#include "HalideBuffer.h"
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_opcode_gpu_pixel_range.h"
#include "dng_opcode_vignette.h"
#include "dng_opcode_vignette_f32.h"
#include "dng_opcode_vignette_p1.h"
#include "dng_opcode_vignette_p1_f32.h"
#include "dng_opcode_vignette_p1_r255.h"
#include "dng_opcode_vignette_r255.h"
#include "gpu_segmented_dispatch.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {

constexpr uint32_t kMaskTableInputBits = 16;  // the kernel's index arithmetic assumes it
constexpr uint32_t kFloatExponentShift = 23;
constexpr int kFloatExponentBias = 127;
constexpr int64_t kMaxAbsMaskCoordinate = (int64_t{1} << 17) - 1;  // |(off + 32768) >> 16|
constexpr int64_t kMaxCarrySum = (int64_t{1} << 32) - 1;           // ol + sl * pos + 32768

// Kernel inputs, kept with the chain: the GPU may still be reading them.
constexpr int kGainTableEntries = 65537;  // dng_opcode_FixVignetteRadial::GainTable16
struct VignetteInputs {
  Buffer<uint32_t> u16_to_f32{kOpcodeConversionEntries};
  Buffer<uint16_t> gain_table{kGainTableEntries};
};

// off = origin + step * pos split as high * 2^16 + low (floor), as the kernel
// expects; the mask coordinate is t(pos) = (off + 32768) >> 16.
struct SplitQ32 {
  int32_t origin_hi, origin_lo, step_hi, step_lo;
};

SplitQ32 splitQ32(int64_t origin, int64_t step) {
  return {static_cast<int32_t>(origin >> 16), static_cast<int32_t>(origin & 0xFFFF),
          static_cast<int32_t>(step >> 16), static_cast<int32_t>(step & 0xFFFF)};
}

// The kernel's 32-bit limbs are exact only while the mask coordinate stays
// below 2^17 and the carry sum fits in 32 bits, at both ends of the axis
// (the coordinate is monotone along it because the step is positive).
bool axisFitsKernel(const char *axis, int64_t origin, int64_t step, int64_t length) {
  const SplitQ32 s = splitQ32(origin, step);
  for (const int64_t pos : {int64_t{0}, length - 1}) {
    const int64_t t = ((origin + step * pos + 32768) >> 16);
    const int64_t carry_sum = s.origin_lo + int64_t{s.step_lo} * pos + 32768;
    if (step <= 0 || t > kMaxAbsMaskCoordinate || t < -kMaxAbsMaskCoordinate ||
        carry_sum > kMaxCarrySum) {
      std::fprintf(stderr,
                   "[Vignette] %s axis outside the kernel's exact range (|t| <= %lld, carry sum <= "
                   "%lld, step > 0): t=%lld carry_sum=%lld step=%lld at position %lld\n",
                   axis, static_cast<long long>(kMaxAbsMaskCoordinate),
                   static_cast<long long>(kMaxCarrySum), static_cast<long long>(t),
                   static_cast<long long>(carry_sum), static_cast<long long>(step),
                   static_cast<long long>(pos));
      return false;
    }
  }
  return true;
}

}  // namespace

bool dng_opcode_gpu_vignette(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                             DngDeviceOpcodeChain &chain) {
  const DngDeviceImage source = chain.current();
  // Whole image is modified (dng_inplace_opcode::ModifiedBounds), so the SDK always gets to its type rules.
  dng_opcode_gpu_check_float_buffer_type(source.source_pixel_type, false);
  if (!dng_opcode_gpu_planes_supported("FixVignetteRadial", source.planes)) return false;
  const bool mosaic = source.planes == kOpcodeMosaicPlanes;
  // A float image (float32 storage) runs the _f32 archives. ponytail: they keep
  // the family's signature and never read the load table; the 16-bit table is bound there.
  const bool is_float = dng_opcode_gpu_runs_float_kernels(source);
  const uint32_t *const u16_to_f32_table =
      is_float ? dng_opcode_gpu_u16_to_f32(kSdkPixelRange16)
               : dng_opcode_gpu_u16_to_f32_checked("FixVignetteRadial", source.pixel_range);
  if (u16_to_f32_table == nullptr) return false;
  const bool eight_bit = source.pixel_range == kSdkPixelRange8;
  auto &vignette = static_cast<dng_opcode_FixVignetteRadial &>(opcode);
  const int width = source.buf->dim[0].extent;
  const int height = source.buf->dim[1].extent;

  // The SDK's own Prepare, on the bounds the SDK would use (dng_inplace_opcode::Apply).
  vignette.Prepare(negative, 1, dng_point(1, 1), source.bounds, source.planes, ttFloat,
                   host.Allocator());
  if (vignette.TableInputBits() != kMaskTableInputBits || vignette.TableOutputBits() > 15) {
    std::fprintf(stderr, "[Vignette] table bits input=%u output=%u, expected input=%u output<=15\n",
                 static_cast<unsigned>(vignette.TableInputBits()),
                 static_cast<unsigned>(vignette.TableOutputBits()), kMaskTableInputBits);
    return false;
  }
  // SDK coordinate = buffer coordinate + bounds origin; fold the origin in.
  const int64_t origin_h = vignette.SrcOriginH() + vignette.SrcStepH() * source.bounds.l;
  const int64_t origin_v = vignette.SrcOriginV() + vignette.SrcStepV() * source.bounds.t;
  if (!axisFitsKernel("horizontal", origin_h, vignette.SrcStepH(), width) ||
      !axisFitsKernel("vertical", origin_v, vignette.SrcStepV(), height)) {
    return false;
  }
  const SplitQ32 h = splitQ32(origin_h, vignette.SrcStepH());
  const SplitQ32 v = splitQ32(origin_v, vignette.SrcStepV());
  // kNorm = 1.0f / (1 << bits): the float with exponent -bits, mantissa 0.
  const uint32_t norm_bits = static_cast<uint32_t>(kFloatExponentBias - vignette.TableOutputBits())
                             << kFloatExponentShift;

  auto inputs = std::make_shared<VignetteInputs>();
  chain.hold(inputs);
  std::memcpy(inputs->u16_to_f32.data(), u16_to_f32_table,
              kOpcodeConversionEntries * sizeof(uint32_t));
  std::memcpy(inputs->gain_table.data(), vignette.GainTable16(), kGainTableEntries * sizeof(uint16_t));
  inputs->u16_to_f32.set_host_dirty();
  inputs->gain_table.set_host_dirty();

  // In place: every pixel reads and writes only itself (design section 6).
  ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("dng_opcode_vignette", source.buf);
  request.segmented.push_back(ceyx::stage3_pointwise_input(source.buf));
  request.fixed.push_back(inputs->u16_to_f32.raw_buffer());
  request.fixed.push_back(inputs->gain_table.raw_buffer());
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        const auto kernel =
            is_float ? (mosaic ? dng_opcode_vignette_p1_f32 : dng_opcode_vignette_f32)
            : mosaic ? (eight_bit ? dng_opcode_vignette_p1_r255 : dng_opcode_vignette_p1)
                     : (eight_bit ? dng_opcode_vignette_r255 : dng_opcode_vignette);
        return kernel(crops[1], inputs->u16_to_f32.raw_buffer(), inputs->gain_table.raw_buffer(),
                      h.origin_hi, h.origin_lo, h.step_hi, h.step_lo, v.origin_hi, v.origin_lo,
                      v.step_hi, v.step_lo, norm_bits, crops[0]);
      });
  if (rc != 0) {
    std::fprintf(stderr, "[Vignette] kernel dispatch failed rc=%d\n", rc);
    return false;
  }
  return true;
}

bool dng_opcode_gpu_vignette_device_buffer_sizes(dng_host &, dng_negative &, dng_opcode &,
                                                 const DngDeviceImage &image, uint32_t &,
                                                 std::vector<uint64_t> &sizes) {
  // The VignetteInputs buffers: the gain table, and u16_to_f32, which only the
  // integer kernels read (a buffer no kernel reads is never copied to the
  // device).
  if (!dng_opcode_gpu_runs_float_kernels(image)) {
    sizes.push_back(sizeof(uint32_t) * kOpcodeConversionEntries);
  }
  sizes.push_back(sizeof(uint16_t) * kGainTableEntries);
  return true;
}
