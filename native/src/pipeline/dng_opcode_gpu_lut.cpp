// MapTable and MapPolynomial on the GPU opcode chain (OL3_GPU_DESIGN.md 3.4, 3.5;
// kernel generators/DngOpcodeLut16Generator.cpp). Both are a function of
// (plane, 16-bit value) only, so the SDK computes a 65536-entry table on the
// host and the kernel gathers from it in place.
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
#include "dng_opcode_lut16.h"
#include "dng_opcode_lut16_p1.h"
#include "gpu_segmented_dispatch.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {

constexpr int kLutEntries = 65536;
constexpr int kRampSide = 256;  // kRampSide^2 == kLutEntries
constexpr uint32_t kRgbPlanes = 3;     // archive dng_opcode_lut16 (3-D interleaved)
constexpr uint32_t kMosaicPlanes = 1;  // archive dng_opcode_lut16_p1 (2-D)

// The SDK's MapPolynomial result for every 16-bit value: the SDK opcode (whole
// image, same stage and coefficients) applied to a one-plane ramp image that
// holds 0..65535.
void buildPolynomialLut(dng_host &host, dng_negative &negative,
                        const dng_opcode_MapPolynomial &source, uint16_t *lut) {
  dng_opcode_MapPolynomial whole(dng_area_spec(), source.PolyDegree(), source.PolyCoefficients());
  whole.SetStage(source.Stage());
  AutoPtr<dng_image> ramp(host.Make_dng_image(dng_rect(kRampSide, kRampSide), 1, ttShort));
  std::vector<uint16_t> values(kLutEntries);
  for (int i = 0; i < kLutEntries; ++i) values[i] = static_cast<uint16_t>(i);
  dng_pixel_buffer pixels;
  pixels.fArea = ramp->Bounds();
  pixels.fPlane = 0;
  pixels.fPlanes = 1;
  pixels.fPixelType = ttShort;
  pixels.fPixelSize = sizeof(uint16_t);
  pixels.fData = values.data();
  pixels.fRowStep = kRampSide;
  pixels.fColStep = 1;
  pixels.fPlaneStep = kLutEntries;
  ramp->Put(pixels);
  whole.Apply(host, negative, ramp);
  pixels.fData = lut;
  ramp->Get(pixels);
}

}  // namespace

bool dng_opcode_gpu_lut(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                        DngDeviceOpcodeChain &chain) {
  const DngDeviceImage image = chain.current();
  if (image.planes != kMosaicPlanes && image.planes != kRgbPlanes) {
    std::fprintf(stderr, "[OpcodeGpu] %s needs a %u- or %u-plane image, got %u planes\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()), kMosaicPlanes, kRgbPlanes,
                 static_cast<unsigned>(image.planes));
    return false;
  }
  const bool mosaic = image.planes == kMosaicPlanes;
  const dng_area_spec *area = nullptr;
  auto table = std::make_shared<Buffer<uint16_t>>(kLutEntries);
  if (opcode.OpcodeID() == dngOpcode_MapTable) {
    const auto &map = static_cast<const dng_opcode_MapTable &>(opcode);
    area = &map.AreaSpec();
    std::memcpy(table->data(), map.Table16(), kLutEntries * sizeof(uint16_t));
  } else {
    const auto &map = static_cast<const dng_opcode_MapPolynomial &>(opcode);
    area = &map.PolyAreaSpec();
    buildPolynomialLut(host, negative, map, table->data());
  }
  DngAreaSpecArgs args;
  if (!dng_opcode_gpu_area_args(*area, image, args)) return true;  // touches no pixel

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
