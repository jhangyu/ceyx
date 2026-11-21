// MapTable and MapPolynomial on the GPU opcode chain (OL3_GPU_DESIGN.md 3.4, 3.5;
// kernel generators/DngOpcodeLut16Generator.cpp). Both are a function of
// (plane, 16-bit value) only, so the SDK computes a 65536-entry table on the
// host and the kernel gathers from it in place.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <dng_host.h>
#include <dng_image.h>
#include <dng_misc_opcodes.h>
#include <dng_negative.h>
#include <dng_opcodes.h>
#include <dng_pixel_buffer.h>

#include "HalideBuffer.h"
#include "dng_halide_device.h"
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_opcode_gpu_pixel_range.h"
#include "dng_opcode_lut16.h"
#include "dng_opcode_lut16_p1.h"
#include "gpu_segmented_dispatch.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {

constexpr int kLutEntries = 65536;
constexpr int kRampSide = 256;  // kRampSide^2 == kLutEntries
constexpr int kByteRampSide = 16;  // kByteRampSide^2 == 256 byte values
constexpr uint16_t kByteMask = 0xFF;

// The SDK's MapPolynomial result for every value of the image's pixel type
// (`eight_bit`: 0..255 on a ttByte ramp, else 0..65535 on a ttShort ramp): the
// SDK opcode (whole image, same stage and coefficients) applied to a one-plane
// ramp image. Entries above 255 stay 0 for an 8-bit image.
void buildPolynomialLut(dng_host &host, dng_negative &negative,
                        const dng_opcode_MapPolynomial &source, bool eight_bit, uint16_t *lut) {
  dng_opcode_MapPolynomial whole(dng_area_spec(), source.PolyDegree(), source.PolyCoefficients());
  whole.SetStage(source.Stage());
  const int side = eight_bit ? kByteRampSide : kRampSide;
  const int count = side * side;
  AutoPtr<dng_image> ramp(host.Make_dng_image(dng_rect(side, side), 1, eight_bit ? ttByte : ttShort));
  std::vector<uint16_t> values(count);
  for (int i = 0; i < count; ++i) values[i] = static_cast<uint16_t>(i);
  std::vector<uint8_t> bytes(values.begin(), values.end());
  dng_pixel_buffer pixels;
  pixels.fArea = ramp->Bounds();
  pixels.fPlane = 0;
  pixels.fPlanes = 1;
  pixels.fPixelType = eight_bit ? ttByte : ttShort;
  pixels.fPixelSize = eight_bit ? sizeof(uint8_t) : sizeof(uint16_t);
  pixels.fData = eight_bit ? static_cast<void *>(bytes.data()) : static_cast<void *>(values.data());
  pixels.fRowStep = side;
  pixels.fColStep = 1;
  pixels.fPlaneStep = count;
  ramp->Put(pixels);
  whole.Apply(host, negative, ramp);
  pixels.fData = eight_bit ? static_cast<void *>(bytes.data()) : static_cast<void *>(lut);
  ramp->Get(pixels);
  if (eight_bit) std::copy(bytes.begin(), bytes.end(), lut);
}

}  // namespace

bool dng_opcode_gpu_lut(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                        DngDeviceOpcodeChain &chain) {
  const DngDeviceImage image = chain.current();
  const bool is_table = opcode.OpcodeID() == dngOpcode_MapTable;
  const dng_area_spec &area =
      is_table ? static_cast<const dng_opcode_MapTable &>(opcode).AreaSpec()
               : static_cast<const dng_opcode_MapPolynomial &>(opcode).PolyAreaSpec();
  if (area.Overlap(image.bounds).IsEmpty()) return true;  // the SDK runs nothing
  const char *const name = dng_opcode_gpu_name(opcode.OpcodeID());
  const bool eight_bit = image.source_pixel_type == ttByte;
  if (!is_table) {
    // MapPolynomial is a float-buffer opcode: refused for ttByte at Stage 1, for ttLong always.
    const auto &map = static_cast<const dng_opcode_MapPolynomial &>(opcode);
    dng_opcode_gpu_check_float_buffer_type(image.source_pixel_type, map.Stage() == 1);
  }
  if (!eight_bit && image.source_pixel_type != ttShort) {
    std::fprintf(stderr, "[OpcodeGpu] %s needs an 8- or 16-bit image, got SDK pixel type %u\n", name,
                 image.source_pixel_type);
    return false;
  }
  if (!dng_opcode_gpu_planes_supported(name, image.planes)) return false;
  const bool mosaic = image.planes == kOpcodeMosaicPlanes;
  auto table = std::make_shared<Buffer<uint16_t>>(kLutEntries);
  if (is_table) {
    std::memcpy(table->data(), static_cast<const dng_opcode_MapTable &>(opcode).Table16(),
                kLutEntries * sizeof(uint16_t));
    // The SDK's table buffer is ttShort; storing it into a ttByte image keeps the low byte
    // (dng_pixel_buffer.cpp:969-972).
    if (eight_bit) {
      for (int i = 0; i < kLutEntries; ++i) (*table)(i) &= kByteMask;
    }
  } else {
    buildPolynomialLut(host, negative, static_cast<const dng_opcode_MapPolynomial &>(opcode),
                       eight_bit, table->data());
  }
  DngAreaSpecArgs args;
  if (!dng_opcode_gpu_area_args(area, image, args)) return true;  // touches no pixel

  table->set_host_dirty();
  if (table->copy_to_device(dng_halide_gpu_device_interface()) != 0) {
    std::fprintf(stderr, "[OpcodeGpu] %s table upload failed\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()));
    return false;
  }
  chain.hold(table);

  // In place: the one segmented binding is both kernel input and output.
  ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("dng_opcode_lut16", image.buf);
  halide_buffer_t *lut = table->raw_buffer();
  request.fixed.push_back(lut);  // whole-table binding the planner must count
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        const auto kernel = mosaic ? dng_opcode_lut16_p1 : dng_opcode_lut16;
        return kernel(crops[0], lut, args.top, args.left, args.bottom, args.right,
                      args.plane_begin, args.plane_end, args.row_pitch, args.col_pitch, crops[0]);
      });
  if (rc != 0) {
    std::fprintf(stderr, "[OpcodeGpu] %s kernel failed rc=%d\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()), rc);
    return false;
  }
  return true;
}
