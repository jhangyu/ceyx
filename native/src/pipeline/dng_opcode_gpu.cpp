#include "dng_opcode_gpu.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <dng_area_task.h>
#include <dng_exceptions.h>
#include <dng_host.h>
#include <dng_image.h>
#include <dng_misc_opcodes.h>
#include <dng_negative.h>
#include <dng_opcode_list.h>
#include <dng_opcodes.h>
#include <dng_pixel_buffer.h>

#include "device_source_upload.h"
#include "dng_halide_device.h"
#include "dng_opcode_gpu_harness.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_pixel_range.h"
#include "gpu_transfer_counters.h"

using Halide::Runtime::Buffer;

size_t dng_opcode_gpu_storage_bytes(DngStorageType type) {
  switch (type) {
    case DngStorageType::kUint16:
      return sizeof(uint16_t);
    case DngStorageType::kUint32:
      return sizeof(uint32_t);
    case DngStorageType::kFloat32:
      return sizeof(float);
  }
  std::fprintf(stderr, "[OpcodeGpu] unknown storage type %u\n", static_cast<unsigned>(type));
  std::abort();
}

namespace {

halide_type_t storageHalideType(DngStorageType type) {
  switch (type) {
    case DngStorageType::kUint16:
      return halide_type_of<uint16_t>();
    case DngStorageType::kUint32:
      return halide_type_of<uint32_t>();
    case DngStorageType::kFloat32:
      return halide_type_of<float>();
  }
  std::fprintf(stderr, "[OpcodeGpu] unknown storage type %u\n", static_cast<unsigned>(type));
  std::abort();
}

}  // namespace

halide_buffer_t *DngDeviceOpcodeChain::allocate(int width, int height, int planes,
                                                DngStorageType storage_type) {
  const halide_device_interface_t *device_interface = dng_halide_gpu_device_interface();
  const halide_type_t type = storageHalideType(storage_type);
  Buffer<void> &buffer = owned_.emplace_back(
      planes == 1 ? Buffer<void>(type, static_cast<void *>(nullptr), width, height)
                  : Buffer<void>::make_interleaved(type, static_cast<void *>(nullptr), width,
                                                   height, planes));
  if (device_interface == nullptr || buffer.device_malloc(device_interface) != 0) {
    std::fprintf(stderr, "[OpcodeGpu] device allocation of %dx%dx%d (%zu-byte elements) failed\n",
                 width, height, planes, dng_opcode_gpu_storage_bytes(storage_type));
    return nullptr;
  }
  return buffer.raw_buffer();
}

const char *dng_opcode_gpu_name(uint32_t opcode_id) {
  static const char *const kNames[] = {
      "Private",          "WarpRectilinear", "WarpFisheye",   "FixVignetteRadial",
      "FixBadPixelsConstant", "FixBadPixelsList", "TrimBounds", "MapTable",
      "MapPolynomial",    "GainMap",         "DeltaPerRow",   "DeltaPerColumn",
      "ScalePerRow",      "ScalePerColumn"};
  return opcode_id < sizeof(kNames) / sizeof(kNames[0]) ? kNames[opcode_id] : "Unknown";
}

bool dng_opcode_gpu_unimplemented(const dng_opcode &opcode) {
  std::fprintf(stderr, "[OpcodeGpu] %s (opcode %u) has no GPU implementation\n",
               dng_opcode_gpu_name(opcode.OpcodeID()), static_cast<unsigned>(opcode.OpcodeID()));
  return false;
}

namespace {

constexpr uint32_t kThreePlaneKernelPlanes = 3;

// Plane count the family's kernel archive is built for; 0 = the family has its
// own plane handling (FixBadPixels) or no kernel. One entry per family, so a
// family that gains a 1-plane kernel changes only its own line.
uint32_t kernelPlanes(uint32_t opcodeId) {
  switch (opcodeId) {
    case dngOpcode_WarpRectilinear:  // 1- and 3-plane archives (dng_opcode_gpu_warp.cpp)
      return 0;
    case dngOpcode_WarpFisheye:
      return kThreePlaneKernelPlanes;
    default:
      return 0;
  }
}

// One opcode on the chain. The bad-pixel opcodes accept only single-plane
// images in the SDK (dng_bad_pixels.cpp: ThrowBadFormat otherwise), so on a
// multi-plane image they fail exactly as the SDK does; single-plane images
// reach them through dng_opcode_gpu_apply_list, called from dng_pipeline.cpp
// (OpcodeList3) and dng_opcode_gpu_run_list_on_image (harness). An opcode the SDK does not know
// (dng_opcode_Unknown) is skipped when optional and a bad-format error
// otherwise, as dng_opcode_Unknown::Apply does.
bool applyOne(dng_host &host, dng_negative &negative, dng_opcode &opcode,
              DngDeviceOpcodeChain &chain) {
  const uint32_t expectedPlanes = kernelPlanes(opcode.OpcodeID());
  if (expectedPlanes != 0 && chain.current().planes != expectedPlanes) {
    std::fprintf(stderr, "[OpcodeGpu] %s needs a %u-plane image, got %u planes\n",
                 dng_opcode_gpu_name(opcode.OpcodeID()), expectedPlanes,
                 static_cast<unsigned>(chain.current().planes));
    return false;
  }
  // The SDK runs nothing (and checks no pixel type) when an in-place opcode modifies no pixel
  // (dng_inplace_opcode::Apply, dng_opcodes.cpp:542-555): one decision for every in-place family.
  if (auto *inplace = dynamic_cast<dng_inplace_opcode *>(&opcode)) {
    if (inplace->ModifiedBounds(chain.current().bounds).IsEmpty()) return true;
  }
  switch (opcode.OpcodeID()) {
    case dngOpcode_WarpRectilinear:
      return dng_opcode_gpu_warp_rectilinear(host, negative, opcode, chain);
    case dngOpcode_WarpFisheye:
      return dng_opcode_gpu_warp_fisheye(host, negative, opcode, chain);
    case dngOpcode_FixVignetteRadial:
      return dng_opcode_gpu_vignette(host, negative, opcode, chain);
    case dngOpcode_FixBadPixelsConstant:
      return dng_opcode_gpu_fix_bad_pixels_constant(host, negative, opcode, chain);
    case dngOpcode_FixBadPixelsList:
      return dng_opcode_gpu_fix_bad_pixels_list(host, negative, opcode, chain);
    case dngOpcode_TrimBounds:
      return dng_opcode_gpu_trim(host, negative, opcode, chain);
    case dngOpcode_MapTable:
    case dngOpcode_MapPolynomial:
      return dng_opcode_gpu_lut(host, negative, opcode, chain);
    case dngOpcode_GainMap:
      return dng_opcode_gpu_gainmap(host, negative, opcode, chain);
    case dngOpcode_DeltaPerRow:
    case dngOpcode_DeltaPerColumn:
    case dngOpcode_ScalePerRow:
    case dngOpcode_ScalePerColumn:
      return dng_opcode_gpu_rowcol(host, negative, opcode, chain);
    default:
      if (!opcode.Optional()) {
        ThrowBadFormat();
      }
      return true;
  }
}

}  // namespace

bool dng_opcode_gpu_apply_list(dng_host &host, dng_negative &negative,
                               const dng_opcode_list &list, DngDeviceOpcodeChain &chain) {
  for (uint32_t i = 0; i < list.Count(); ++i) {
    dng_opcode &opcode = const_cast<dng_opcode &>(list.Entry(i));
    if (!opcode.AboutToApply(host, negative)) continue;
    if (!applyOne(host, negative, opcode, chain)) {
      std::fprintf(stderr, "[OpcodeGpu] opcode list stage %u entry %u (%s) failed\n",
                   static_cast<unsigned>(opcode.Stage()), static_cast<unsigned>(i),
                   dng_opcode_gpu_name(opcode.OpcodeID()));
      return false;
    }
  }
  return true;
}

bool dng_opcode_gpu_area_args(const dng_area_spec &spec, const DngDeviceImage &image,
                              DngAreaSpecArgs &args) {
  const dng_rect overlap = spec.Overlap(image.bounds);
  if (overlap.IsEmpty()) return false;
  const uint32_t plane_end = std::min(spec.Plane() + spec.Planes(), image.planes);
  if (spec.Plane() >= plane_end) return false;
  args.top = overlap.t - image.bounds.t;
  args.left = overlap.l - image.bounds.l;
  args.bottom = overlap.b - image.bounds.t;
  args.right = overlap.r - image.bounds.l;
  args.plane_begin = static_cast<int32_t>(spec.Plane());
  args.plane_end = static_cast<int32_t>(plane_end);
  args.row_pitch = static_cast<int32_t>(spec.RowPitch());
  args.col_pitch = static_cast<int32_t>(spec.ColPitch());
  // An empty spec area covers the whole image (dng_area_spec::Overlap).
  const dng_rect area = spec.Area().IsEmpty() ? image.bounds : spec.Area();
  args.row_index0 = (overlap.t - area.t) / args.row_pitch;
  args.col_index0 = (overlap.l - area.l) / args.col_pitch;
  return true;
}

DngDeviceImage dng_opcode_gpu_upload(const dng_image &image, DngDeviceOpcodeChain &owner) {
  DngDeviceImage result;
  const uint32_t pixel_type = image.PixelType();
  const bool eight_bit = pixel_type == ttByte;
  // Storage per SDK pixel type: 8/16-bit -> uint16, 32-bit integer -> uint32, float -> float32
  // (values unconverted; the SDK PixelRange travels as pixel_range).
  DngStorageType storage = DngStorageType::kUint16;
  if (pixel_type == ttLong) storage = DngStorageType::kUint32;
  if (pixel_type == ttFloat) storage = DngStorageType::kFloat32;
  if ((pixel_type != ttShort && pixel_type != ttLong && pixel_type != ttFloat && !eight_bit) ||
      image.Bounds().IsEmpty()) {
    std::fprintf(stderr,
                 "[OpcodeGpu] upload needs a non-empty 8-, 16-, 32-bit integer or float image "
                 "(pixel type %u)\n",
                 static_cast<unsigned>(pixel_type));
    return result;
  }
  const uint32_t width = image.Width(), height = image.Height(), planes = image.Planes();
  const size_t element_bytes = dng_opcode_gpu_storage_bytes(storage);
  const uint32_t element_type = eight_bit ? ttShort : pixel_type;  // the uploaded element's SDK type
  // A single-tile, densely interleaved host image is read in place; anything
  // else is gathered into one interleaved copy.
  const dng_const_tile_buffer tile(image, image.Bounds());
  const void *pixels = nullptr;
  std::vector<uint8_t> gathered;  // element_bytes per sample
  if (eight_bit) {
    // Values 0..255 are widened as they are (pixel_range 255), not scaled to 16 bits.
    const size_t count = static_cast<size_t>(width) * height * planes;
    std::vector<uint8_t> bytes(count);
    dng_pixel_buffer gather;
    gather.fArea = image.Bounds();
    gather.fPlane = 0;
    gather.fPlanes = planes;
    gather.fPixelType = ttByte;
    gather.fPixelSize = sizeof(uint8_t);
    gather.fData = bytes.data();
    gather.fRowStep = static_cast<int32>(width * planes);
    gather.fColStep = static_cast<int32>(planes);
    gather.fPlaneStep = 1;
    image.Get(gather);
    gathered.resize(count * element_bytes);
    ceyx::widen_bytes_to_uint16(bytes.data(), count, count, 1,
                                reinterpret_cast<uint16_t *>(gathered.data()));
    pixels = gathered.data();
  } else if (tile.fPixelType == element_type && tile.fPlanes == static_cast<int32>(planes) &&
      tile.fRowStep == static_cast<int32>(width * planes) &&
      tile.fColStep == static_cast<int32>(planes) && tile.fPlaneStep == 1) {
    pixels = tile.ConstPixel(image.Bounds().t, image.Bounds().l, 0);
  }
  if (pixels == nullptr) {
    gathered.resize(static_cast<size_t>(width) * height * planes * element_bytes);
    dng_pixel_buffer gather;
    gather.fArea = image.Bounds();
    gather.fPlane = 0;
    gather.fPlanes = planes;
    gather.fPixelType = element_type;
    gather.fPixelSize = static_cast<uint32>(element_bytes);
    gather.fData = gathered.data();
    gather.fRowStep = static_cast<int32>(width * planes);
    gather.fColStep = static_cast<int32>(planes);
    gather.fPlaneStep = 1;
    image.Get(gather);
    pixels = gathered.data();
  }
  const halide_type_t type = storageHalideType(storage);
  void *const data = const_cast<void *>(pixels);
  Buffer<void> source =
      planes == 1 ? Buffer<void>(type, data, static_cast<int>(width), static_cast<int>(height))
                  : Buffer<void>::make_interleaved(type, data, static_cast<int>(width),
                                                   static_cast<int>(height),
                                                   static_cast<int>(planes));
  source.set_host_dirty();
  halide_buffer_t *device = owner.allocate(static_cast<int>(width), static_cast<int>(height),
                                           static_cast<int>(planes), storage);
  if (device == nullptr) return result;
  const int rc = halide_buffer_copy(nullptr, source.raw_buffer(), dng_halide_gpu_device_interface(),
                                    device);
  if (rc != 0) {
    std::fprintf(stderr, "[OpcodeGpu] host-to-device upload failed rc=%d\n", rc);
    return result;
  }
  ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kHostToDevice, source.size_in_bytes());
  result.buf = device;
  result.bounds = image.Bounds();
  result.planes = planes;
  result.storage_type = storage;
  result.pixel_range = image.PixelRange();  // 255, 65535, 0xFFFFFFFF, or 0 for float
  result.source_pixel_type = pixel_type;
  return result;
}

namespace {

// The body of the dng_opcode_gpu_copy_to_host overloads: `dst_interleaved`
// holds elements of `dst_type`, which must be the image's storage type.
bool copyToHost(const DngDeviceImage &image, void *dst_interleaved, DngStorageType dst_type,
                int32_t row_step_elements) {
  if (!image.buf || !dst_interleaved) return false;
  if (image.storage_type != dst_type) {
    std::fprintf(stderr,
                 "[OpcodeGpu] device-to-host copy: destination storage type %u, image storage "
                 "type %u\n",
                 static_cast<unsigned>(dst_type), static_cast<unsigned>(image.storage_type));
    return false;
  }
  const int width = image.buf->dim[0].extent;
  const int height = image.buf->dim[1].extent;
  const int planes = static_cast<int>(image.planes);
  const int expected_dimensions = planes == 1 ? 2 : 3;
  if (image.buf->dimensions != expected_dimensions) {
    std::fprintf(stderr, "[OpcodeGpu] device-to-host copy: %d planes need a %d-D buffer, got %d-D\n",
                 planes, expected_dimensions, image.buf->dimensions);
    return false;
  }
  if (row_step_elements < width * planes) return false;
  halide_dimension_t shape[3] = {
      {0, width, planes, 0},
      {0, height, row_step_elements, 0},
      {0, planes, 1, 0},
  };
  Buffer<void> host_view(storageHalideType(image.storage_type), dst_interleaved,
                         expected_dimensions, shape);
  if (halide_buffer_copy(nullptr, image.buf, nullptr, host_view.raw_buffer()) != 0) {
    std::fprintf(stderr, "[OpcodeGpu] device-to-host copy failed\n");
    return false;
  }
  ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kDeviceToHost, host_view.size_in_bytes());
  return true;
}

}  // namespace

bool dng_opcode_gpu_copy_to_host(const DngDeviceImage &image, uint16_t *dst_interleaved,
                                 int32_t row_step_elements) {
  return copyToHost(image, dst_interleaved, DngStorageType::kUint16, row_step_elements);
}

bool dng_opcode_gpu_copy_to_host(const DngDeviceImage &image, float *dst_interleaved,
                                 int32_t row_step_elements) {
  return copyToHost(image, dst_interleaved, DngStorageType::kFloat32, row_step_elements);
}

namespace {

uint64_t deviceToHostCount(uint64_t *bytes_out) {
  uint64_t bytes[4] = {}, counts[4] = {};
  ceyx_debug_gpu_transfer_counters(bytes, counts);
  const int kind = static_cast<int>(ceyx::GpuTransferKind::kDeviceToHost);
  *bytes_out = bytes[kind];
  return counts[kind];
}

}  // namespace

bool dng_opcode_gpu_run_list_on_image(dng_host &host, dng_negative &negative,
                                      const dng_opcode_list &list, const dng_image &input,
                                      AutoPtr<dng_image> &output, DngOpcodeGpuRunStats *stats) {
  DngDeviceOpcodeChain chain{DngDeviceImage{}};
  const DngDeviceImage seed = dng_opcode_gpu_upload(input, chain);
  if (!seed.buf) return false;
  chain.replace(seed);
  uint64_t bytes_before = 0, bytes_after = 0;
  const uint64_t copies_before = deviceToHostCount(&bytes_before);
  const bool applied = dng_opcode_gpu_apply_list(host, negative, list, chain);
  const uint64_t copies_after = deviceToHostCount(&bytes_after);
  if (stats) {
    stats->device_to_host_copies = copies_after - copies_before;
    stats->device_to_host_bytes = bytes_after - bytes_before;
  }
  if (!applied) return false;
  const DngDeviceImage &result = chain.current();
  // The output's SDK pixel type follows the storage (uint16 storage -> ttShort).
  const uint32_t pixel_type = result.storage_type == DngStorageType::kFloat32  ? ttFloat
                              : result.storage_type == DngStorageType::kUint32 ? ttLong
                                                                               : ttShort;
  const size_t element_bytes = dng_opcode_gpu_storage_bytes(result.storage_type);
  output.Reset(host.Make_dng_image(result.bounds, result.planes, pixel_type));
  dng_pixel_buffer pixels;
  pixels.fArea = result.bounds;
  pixels.fPlane = 0;
  pixels.fPlanes = result.planes;
  pixels.fPixelType = pixel_type;
  pixels.fPixelSize = static_cast<uint32>(element_bytes);
  std::vector<uint8_t> data(static_cast<size_t>(result.bounds.W()) * result.bounds.H() *
                            result.planes * element_bytes);
  pixels.fData = data.data();
  pixels.fRowStep = static_cast<int32>(result.bounds.W() * result.planes);
  pixels.fColStep = static_cast<int32>(result.planes);
  pixels.fPlaneStep = 1;
  if (!copyToHost(result, data.data(), result.storage_type, pixels.fRowStep)) return false;
  output->Put(pixels);
  return true;
}
