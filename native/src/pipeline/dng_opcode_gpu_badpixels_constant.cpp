// FixBadPixelsConstant on the GPU opcode chain (kernel
// generators/DngOpcodeBadPixelsConstantGenerator.cpp). The SDK fixes the image
// in place but reads only unmodified neighbours (dng_bad_pixels.cpp, deferred
// writes), so the kernel writes a new chain buffer. Any opcode list.
#include <cstdio>

#include <dng_exceptions.h>
#include <dng_host.h>
#include <dng_memory_stream.h>
#include <dng_opcodes.h>

#include "dng_opcode_bad_pixels_constant.h"
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_badpixels_input.h"
#include "dng_opcode_gpu_kinds.h"
#include "stage3_segment_request.h"

bool dng_opcode_gpu_fix_bad_pixels_constant(dng_host &host, dng_negative &, dng_opcode &opcode,
                                            DngDeviceOpcodeChain &chain) {
  const DngDeviceImage source = chain.current();
  // dng_opcode_FixBadPixelsConstant::Apply checks the input before its
  // empty-bounds return (dng_bad_pixels.cpp:128-138). An 8-bit file after
  // linearization is ttShort, so the Stage 1 source type is not part of it.
  dng_opcode_gpu_require_bad_pixel_input(source);
  if (source.bounds.IsEmpty()) return true;

  // fConstant and fBayerPhase are private; the opcode's own serialization
  // (PutData: byte count 8, constant, phase) is the one public reader.
  dng_memory_stream stream(host.Allocator());
  opcode.PutData(stream);
  stream.SetReadPosition(0);
  stream.Get_uint32();  // byte count, always 8 (dng_bad_pixels.cpp:88)
  const uint32 constant = stream.Get_uint32();
  const uint32 phase = stream.Get_uint32();

  const int32_t width = static_cast<int32_t>(source.bounds.W());
  const int32_t height = static_cast<int32_t>(source.bounds.H());
  // IsGreen: ((uint32) row + (uint32) col + phase + (phase >> 1)) & 1 == 0 on SDK
  // coordinates = buffer coordinate + bounds origin.
  const int32_t green_parity = static_cast<int32_t>(
      (static_cast<uint32>(source.bounds.t) + static_cast<uint32>(source.bounds.l) + phase +
       (phase >> 1)) &
      1u);

  halide_buffer_t *output = chain.allocate(width, height, 1);
  if (output == nullptr) return false;

  ceyx::GpuSegmentRequest request =
      ceyx::stage3_segment_request("dng_opcode_bad_pixels_constant", output);
  // 5x5 neighbourhood, edge 2x2 phase repeat.
  request.segmented.push_back(ceyx::stage3_cfa_input(source.buf, 2, 2));
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        return dng_opcode_bad_pixels_constant(crops[1], static_cast<uint16_t>(constant),
                                              green_parity, width, height, crops[0]);
      });
  if (rc != 0) {
    std::fprintf(stderr, "[OpcodeGpu] FixBadPixelsConstant kernel failed rc=%d\n", rc);
    return false;
  }
  DngDeviceImage next = source;
  next.buf = output;
  chain.replace(next);
  return true;
}

bool dng_opcode_gpu_fix_bad_pixels_constant_device_buffer_sizes(dng_host &, dng_negative &,
                                                                dng_opcode &,
                                                                const DngDeviceImage &image,
                                                                uint32_t &chain_images,
                                                                std::vector<uint64_t> &) {
  // The `output` image, unless the step returns first on empty bounds.
  chain_images = image.bounds.IsEmpty() ? 0 : 1;
  return true;
}
