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
#include "dng_opcode_gpu_kinds.h"
#include "stage3_segment_request.h"

namespace {

// The kernel's 2-D view (x, y) of a single-plane chain buffer: same device
// allocation, same dim 0 / dim 1.
// ponytail: identity once the chain allocates single-plane images as 2-D
// buffers (LIN seam section 3); delete at that rebase.
halide_buffer_t planeView(const halide_buffer_t *buffer) {
  halide_buffer_t view = *buffer;
  view.dimensions = 2;
  return view;
}

}  // namespace

bool dng_opcode_gpu_fix_bad_pixels_constant(dng_host &host, dng_negative &, dng_opcode &opcode,
                                            DngDeviceOpcodeChain &chain) {
  const DngDeviceImage source = chain.current();
  // The SDK's check (dng_opcode_FixBadPixelsConstant::Apply), same error; the
  // chain stores 16-bit pixels.
  if (source.planes != 1) {
    ThrowBadFormat();
  }
  if (source.bounds.IsEmpty()) return true;

  // fConstant and fBayerPhase are private; the opcode's own serialization
  // (PutData: byte count 8, constant, phase) is the one public reader.
  dng_memory_stream stream(host.Allocator());
  opcode.PutData(stream);
  stream.SetReadPosition(0);
  const uint32 byte_count = stream.Get_uint32();
  if (byte_count != 8) {
    std::fprintf(stderr, "[OpcodeGpu] FixBadPixelsConstant data: expected 8 bytes, got %u\n",
                 static_cast<unsigned>(byte_count));
    return false;
  }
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
  halide_buffer_t source_view = planeView(source.buf);
  halide_buffer_t output_view = planeView(output);

  ceyx::GpuSegmentRequest request =
      ceyx::stage3_segment_request("dng_opcode_bad_pixels_constant", &output_view);
  // 5x5 neighbourhood, edge 2x2 phase repeat.
  request.segmented.push_back(ceyx::stage3_cfa_input(&source_view, 2, 2));
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        return dng_opcode_bad_pixels_constant(crops[1], static_cast<uint16_t>(constant),
                                              green_parity, width, height, crops[0]);
      });
  if (rc != 0) {
    std::fprintf(stderr, "[OpcodeGpu] FixBadPixelsConstant kernel failed rc=%d\n", rc);
    return false;
  }
  output->flags = output_view.flags;  // the kernel marks the view device-dirty
  DngDeviceImage next = source;
  next.buf = output;
  chain.replace(next);
  return true;
}
