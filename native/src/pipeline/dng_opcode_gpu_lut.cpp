// MapTable and MapPolynomial on the GPU opcode chain (OL3_GPU_DESIGN.md 3.4, 3.5;
// kernel generators/DngOpcodeLut16Generator.cpp). Both are a function of
// (plane, 16-bit value) only, so the SDK computes a 65536-entry table on the
// host and the kernel gathers from it in place. A 32-bit integer or float
// image MapTable also rewrites its modified rectangle through the SDK's 16-bit
// buffer; a float image MapPolynomial is evaluated per pixel (the archive
// suffix _u32 / _f32 follows the chain image's storage type).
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
#include "dng_opcode_lut16_f32.h"
#include "dng_opcode_lut16_p1.h"
#include "dng_opcode_lut16_p1_f32.h"
#include "dng_opcode_lut16_p1_u32.h"
#include "dng_opcode_lut16_u32.h"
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

// The float32 archive's `mode` (generators/DngOpcodeLut16Generator.cpp FloatMode).
enum FloatMode : int32_t {
  kModeTable = 0,
  kModeConstant = 1,
  kModeScale = 2,
  kModeHorner = 3,
  kModePowerSeries = 4,
};
constexpr uint32_t kHornerMaxDegree = 4;  // ProcessArea cases 1..4; larger degrees: power series
constexpr int kCoefficientCount = dng_opcode_MapPolynomial::kMaxDegree + 1;

// Kernel inputs of the float32 archive, kept with the chain.
struct FloatInputs {
  Buffer<uint32_t> u16_to_f32;
  Buffer<uint32_t> coefficients{kCoefficientCount};
  int32_t mode = kModeTable;
  int32_t degree = 0;
};

uint32_t floatBits(real32 value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// MapPolynomial on a float image (dng_opcode_MapPolynomial::ProcessArea): the
// SDK branch and fCoefficient32 = (real32) (fCoefficient[j] * 1.0), since
// BufferPixelType scales by 1 for ttFloat at every stage.
void describeFloatPolynomial(const dng_opcode_MapPolynomial &map, FloatInputs &inputs) {
  const uint32_t degree = map.PolyDegree();
  real32 coefficient32[kCoefficientCount] = {};
  for (uint32_t j = 0; j <= degree; ++j) coefficient32[j] = static_cast<real32>(map.PolyCoefficients()[j]);
  if (degree == 0) {
    inputs.mode = kModeConstant;
  } else if (degree == 1 && coefficient32[0] == 0.0f) {
    if (coefficient32[1] > 0.0f) {
      inputs.mode = kModeScale;
    } else {
      // The SDK writes the literal 0.0f; Pin_real32 (0, +0, 1) is +0 (c0 may be -0).
      inputs.mode = kModeConstant;
      coefficient32[0] = 0.0f;
    }
  } else {
    inputs.mode = degree <= kHornerMaxDegree ? kModeHorner : kModePowerSeries;
  }
  inputs.degree = static_cast<int32_t>(degree);
  for (int j = 0; j < kCoefficientCount; ++j) inputs.coefficients(j) = floatBits(coefficient32[j]);
}

// The kernel's area scalars for a uint32 or float32 MapTable: the SDK converts
// the whole modified rectangle even when the plane range selects no plane, so
// that case keeps the rectangle with an empty plane range.
void tableRoundTripArgs(const dng_area_spec &area, const DngDeviceImage &image, DngAreaSpecArgs &args) {
  if (dng_opcode_gpu_area_args(area, image, args)) return;
  const dng_rect overlap = area.Overlap(image.bounds);  // non-empty: applyOne skips an empty one
  args = DngAreaSpecArgs{};
  args.top = overlap.t - image.bounds.t;
  args.left = overlap.l - image.bounds.l;
  args.bottom = overlap.b - image.bounds.t;
  args.right = overlap.r - image.bounds.l;
}

}  // namespace

bool dng_opcode_gpu_lut(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                        DngDeviceOpcodeChain &chain) {
  const DngDeviceImage image = chain.current();
  const bool is_table = opcode.OpcodeID() == dngOpcode_MapTable;
  const dng_area_spec &area =
      is_table ? static_cast<const dng_opcode_MapTable &>(opcode).AreaSpec()
               : static_cast<const dng_opcode_MapPolynomial &>(opcode).PolyAreaSpec();
  const char *const name = dng_opcode_gpu_name(opcode.OpcodeID());
  const bool eight_bit = image.source_pixel_type == ttByte;
  const bool is_long = image.source_pixel_type == ttLong;
  const bool is_float = dng_opcode_gpu_runs_float_kernels(image);
  if (!is_table) {
    // MapPolynomial is a float-buffer opcode: refused for ttByte at Stage 1, for ttLong always.
    const auto &map = static_cast<const dng_opcode_MapPolynomial &>(opcode);
    dng_opcode_gpu_check_float_buffer_type(image.source_pixel_type, map.Stage() == 1);
  }
  // Storage follows the SDK pixel type: uint16 (8/16-bit), uint32 (_u32 archives), float32 (_f32).
  if (!eight_bit && !is_long && !is_float && image.source_pixel_type != ttShort) {
    std::fprintf(stderr,
                 "[OpcodeGpu] %s needs an 8-, 16-, 32-bit integer or float image, got SDK pixel type %u\n",
                 name, image.source_pixel_type);
    return false;
  }
  if (!dng_opcode_gpu_planes_supported(name, image.planes)) return false;
  const bool mosaic = image.planes == kOpcodeMosaicPlanes;
  auto table = std::make_shared<Buffer<uint16_t>>(kLutEntries);
  std::shared_ptr<FloatInputs> float_inputs;
  if (is_float) {
    float_inputs = std::make_shared<FloatInputs>();
    const uint32_t *const load = dng_opcode_gpu_u16_to_f32(kSdkPixelRange16);
    float_inputs->u16_to_f32 = Buffer<uint32_t>(const_cast<uint32_t *>(load), kOpcodeConversionEntries);
    float_inputs->coefficients.fill(0);
  }
  if (is_table) {
    std::memcpy(table->data(), static_cast<const dng_opcode_MapTable &>(opcode).Table16(),
                kLutEntries * sizeof(uint16_t));
    // The SDK's table buffer is ttShort; storing it into a ttByte image keeps the low byte
    // (dng_pixel_buffer.cpp:969-972).
    if (eight_bit) {
      for (int i = 0; i < kLutEntries; ++i) (*table)(i) &= kByteMask;
    }
  } else if (is_float) {
    table->fill(0);  // not read: the float32 archive evaluates the polynomial per pixel
    describeFloatPolynomial(static_cast<const dng_opcode_MapPolynomial &>(opcode), *float_inputs);
  } else {
    table->fill(0);  // an 8-bit table fills only entries 0..255
    buildPolynomialLut(host, negative, static_cast<const dng_opcode_MapPolynomial &>(opcode),
                       eight_bit, table->data());
  }
  DngAreaSpecArgs args;
  if (is_table && (is_long || is_float)) {
    tableRoundTripArgs(area, image, args);
  } else if (!dng_opcode_gpu_area_args(area, image, args)) {
    return true;  // touches no pixel
  }

  table->set_host_dirty();
  if (table->copy_to_device(dng_halide_gpu_device_interface()) != 0) {
    std::fprintf(stderr, "[OpcodeGpu] %s table upload failed\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()));
    return false;
  }
  chain.hold(table);
  if (float_inputs) {
    float_inputs->u16_to_f32.set_host_dirty();
    float_inputs->coefficients.set_host_dirty();
    chain.hold(float_inputs);
  }

  // In place: the one segmented binding is both kernel input and output.
  ceyx::GpuSegmentRequest request = ceyx::stage3_segment_request("dng_opcode_lut16", image.buf);
  halide_buffer_t *lut = table->raw_buffer();
  request.fixed.push_back(lut);  // whole-table binding the planner must count
  if (float_inputs) {
    request.fixed.push_back(float_inputs->u16_to_f32.raw_buffer());
    request.fixed.push_back(float_inputs->coefficients.raw_buffer());
  }
  const int rc = ceyx::gpu_run_segmented(
      request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
        if (is_float) {
          const auto kernel = mosaic ? dng_opcode_lut16_p1_f32 : dng_opcode_lut16_f32;
          return kernel(crops[0], lut, args.top, args.left, args.bottom, args.right,
                        args.plane_begin, args.plane_end, args.row_pitch, args.col_pitch,
                        float_inputs->u16_to_f32.raw_buffer(),
                        float_inputs->coefficients.raw_buffer(), float_inputs->mode,
                        float_inputs->degree, crops[0]);
        }
        const auto kernel = is_long ? (mosaic ? dng_opcode_lut16_p1_u32 : dng_opcode_lut16_u32)
                                    : (mosaic ? dng_opcode_lut16_p1 : dng_opcode_lut16);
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

bool dng_opcode_gpu_lut_device_buffer_sizes(dng_host &, dng_negative &, dng_opcode &,
                                            const DngDeviceImage &image, uint32_t &,
                                            std::vector<uint64_t> &sizes) {
  // The table, and for the float kernels the FloatInputs buffers.
  sizes.push_back(sizeof(uint16_t) * kLutEntries);
  if (dng_opcode_gpu_runs_float_kernels(image)) {
    sizes.push_back(sizeof(uint32_t) * kOpcodeConversionEntries);
    sizes.push_back(sizeof(uint32_t) * kCoefficientCount);
  }
  return true;
}
