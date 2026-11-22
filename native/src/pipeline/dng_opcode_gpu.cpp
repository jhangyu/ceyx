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
#include "raw_persistent_device_arena.h"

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

DngDeviceOpcodeChain::~DngDeviceOpcodeChain() {
  // Detach, never device-free (the arena's invariant I-D): a Buffer destructor
  // would otherwise device_free the slot's memory. Reuse by the next chain on
  // this lane is safe: the lane's GPU work runs in order on one queue, and
  // a completed decode has already waited for its Stage 4 kernel
  // (dng_render_halide.cpp, the retire sync before delivery).
  if (arena_ == nullptr) return;
  for (Buffer<void> &buffer : owned_) arena_->detach_region(buffer.raw_buffer());
}

halide_buffer_t *DngDeviceOpcodeChain::allocate(int width, int height, int planes,
                                                DngStorageType storage_type) {
  const halide_device_interface_t *device_interface = dng_halide_gpu_device_interface();
  const halide_type_t type = storageHalideType(storage_type);
  Buffer<void> &buffer = owned_.emplace_back(
      planes == 1 ? Buffer<void>(type, static_cast<void *>(nullptr), width, height)
                  : Buffer<void>::make_interleaved(type, static_cast<void *>(nullptr), width,
                                                   height, planes));
  if (!arena_queried_) {
    arena_ = ceyx::raw_persistent_device_arena_for_current_lane();
    arena_queried_ = true;
  }
  if (arena_ != nullptr) {
    if (!arena_->bind_opcode_chain_slot(buffer.raw_buffer(), buffer.size_in_bytes())) {
      std::fprintf(stderr,
                   "[OpcodeGpu] arena opcode chain slot of %dx%dx%d (%zu-byte elements, %zu "
                   "bytes) failed to bind (arena message above)\n",
                   width, height, planes, dng_opcode_gpu_storage_bytes(storage_type),
                   buffer.size_in_bytes());
      return nullptr;
    }
    return buffer.raw_buffer();
  }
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

// One opcode family: its chain step and the device buffers that step would
// keep (dng_opcode_gpu_device_buffer_sizes). Every family has both, so a new
// family cannot run without being sized.
struct OpcodeFamily {
  bool (*apply)(dng_host &, dng_negative &, dng_opcode &, DngDeviceOpcodeChain &);
  bool (*device_buffer_sizes)(dng_host &, dng_negative &, dng_opcode &, const DngDeviceImage &,
                              uint32_t &, std::vector<uint64_t> &);
};

constexpr OpcodeFamily kWarpRectilinear{dng_opcode_gpu_warp_rectilinear,
                                        dng_opcode_gpu_warp_device_buffer_sizes};
constexpr OpcodeFamily kWarpFisheye{dng_opcode_gpu_warp_fisheye,
                                    dng_opcode_gpu_warp_device_buffer_sizes};
constexpr OpcodeFamily kVignette{dng_opcode_gpu_vignette, dng_opcode_gpu_vignette_device_buffer_sizes};
constexpr OpcodeFamily kFixBadPixelsConstant{
    dng_opcode_gpu_fix_bad_pixels_constant,
    dng_opcode_gpu_fix_bad_pixels_constant_device_buffer_sizes};
constexpr OpcodeFamily kFixBadPixelsList{dng_opcode_gpu_fix_bad_pixels_list,
                                         dng_opcode_gpu_fix_bad_pixels_list_device_buffer_sizes};
constexpr OpcodeFamily kTrimBounds{dng_opcode_gpu_trim, dng_opcode_gpu_trim_device_buffer_sizes};
constexpr OpcodeFamily kLut{dng_opcode_gpu_lut, dng_opcode_gpu_lut_device_buffer_sizes};
constexpr OpcodeFamily kGainMap{dng_opcode_gpu_gainmap, dng_opcode_gpu_gainmap_device_buffer_sizes};
constexpr OpcodeFamily kRowColumn{dng_opcode_gpu_rowcol, dng_opcode_gpu_rowcol_device_buffer_sizes};

// The family that runs `opcode` on an image with `bounds`, or nullptr when
// nothing runs. The bad-pixel opcodes accept only single-plane images in the
// SDK (dng_bad_pixels.cpp: ThrowBadFormat otherwise), so on a multi-plane
// image they fail exactly as the SDK does. An opcode the SDK does not know
// (dng_opcode_Unknown) is skipped when optional and a bad-format error
// otherwise, as dng_opcode_Unknown::Apply does.
const OpcodeFamily *familyToRun(dng_opcode &opcode, const dng_rect &bounds) {
  // The SDK runs nothing (and checks no pixel type) when an in-place opcode modifies no pixel
  // (dng_inplace_opcode::Apply, dng_opcodes.cpp:542-555): one decision for every in-place family.
  if (auto *inplace = dynamic_cast<dng_inplace_opcode *>(&opcode)) {
    if (inplace->ModifiedBounds(bounds).IsEmpty()) return nullptr;
  }
  switch (opcode.OpcodeID()) {
    case dngOpcode_WarpRectilinear:
      return &kWarpRectilinear;
    case dngOpcode_WarpFisheye:
      return &kWarpFisheye;
    case dngOpcode_FixVignetteRadial:
      return &kVignette;
    case dngOpcode_FixBadPixelsConstant:
      return &kFixBadPixelsConstant;
    case dngOpcode_FixBadPixelsList:
      return &kFixBadPixelsList;
    case dngOpcode_TrimBounds:
      return &kTrimBounds;
    case dngOpcode_MapTable:
    case dngOpcode_MapPolynomial:
      return &kLut;
    case dngOpcode_GainMap:
      return &kGainMap;
    case dngOpcode_DeltaPerRow:
    case dngOpcode_DeltaPerColumn:
    case dngOpcode_ScalePerRow:
    case dngOpcode_ScalePerColumn:
      return &kRowColumn;
    default:
      if (!opcode.Optional()) {
        ThrowBadFormat();
      }
      return nullptr;
  }
}

// One opcode on the chain; single-plane images reach the bad-pixel families
// through dng_opcode_gpu_apply_list, called from dng_pipeline.cpp and
// dng_opcode_gpu_run_list_on_image (harness).
bool applyOne(dng_host &host, dng_negative &negative, dng_opcode &opcode,
              DngDeviceOpcodeChain &chain) {
  const OpcodeFamily *family = familyToRun(opcode, chain.current().bounds);
  return family == nullptr || family->apply(host, negative, opcode, chain);
}

}  // namespace

bool dng_opcode_gpu_device_buffer_sizes(dng_host &host, dng_negative &negative,
                                        dng_opcode &opcode, const DngDeviceImage &image,
                                        uint32_t &chain_images, std::vector<uint64_t> &sizes) {
  chain_images = 0;
  const OpcodeFamily *family = familyToRun(opcode, image.bounds);
  return family == nullptr ||
         family->device_buffer_sizes(host, negative, opcode, image, chain_images, sizes);
}

uint64_t dng_opcode_gpu_chain_buffer_bytes(int width, int height, int planes,
                                           DngStorageType storage_type) {
  const uint64_t bytes = uint64_t(width) * uint64_t(height) * uint64_t(planes) *
                         dng_opcode_gpu_storage_bytes(storage_type);
  // allocate() binds an arena opcode chain slot, whose size rounds up to the
  // arena alignment.
  const uint64_t alignment = ceyx::kRawDeviceArenaAlignmentBytes;
  return (bytes + alignment - 1) / alignment * alignment;
}

bool dng_opcode_gpu_runs_float_kernels(const DngDeviceImage &image) {
  return image.source_pixel_type == ttFloat;
}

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

bool dng_opcode_gpu_storage_of(uint32_t pixel_type, DngStorageType &storage) {
  switch (pixel_type) {
    case ttByte:
    case ttShort:
      storage = DngStorageType::kUint16;
      return true;
    case ttLong:
      storage = DngStorageType::kUint32;
      return true;
    case ttFloat:
      storage = DngStorageType::kFloat32;
      return true;
    default:
      return false;
  }
}

bool dng_pixel_type_has_float32_stage2(uint32_t pixel_type) {
  return pixel_type == ttLong || pixel_type == ttFloat;
}

float dng_opcode_gpu_stage4_source_scale(const DngDeviceImage &image) {
  if (image.storage_type == DngStorageType::kFloat32) return 1.0f;
  if (image.storage_type == DngStorageType::kUint16 && image.pixel_range != 0) {
    return 1.0f / static_cast<float>(image.pixel_range);
  }
  std::fprintf(stderr,
               "[OpcodeGpu] Stage 4 source scale: expected float32 storage or uint16 with a "
               "non-zero pixel range, got storage type %u pixel range %u\n",
               static_cast<unsigned>(image.storage_type), static_cast<unsigned>(image.pixel_range));
  std::abort();
}

DngDeviceImage dng_opcode_gpu_upload(const dng_image &image, DngDeviceOpcodeChain &owner) {
  // Owned memory, not the lane's upload region: this upload may run while
  // Stage 3 holds that region (a host image uploaded while a decode holds
  // the lane). The chain holds the upload, so its buffers outlive the chain's kernels.
  auto upload = std::make_shared<ceyx::DeviceSourceUpload>(ceyx::DeviceSourceMemory::kOwned);
  owner.hold(upload);
  return dng_opcode_gpu_upload_into(image, *upload, nullptr);
}

DngDeviceImage dng_opcode_gpu_upload_into(const dng_image &image, ceyx::DeviceSourceUpload &upload,
                                          ceyx::RawPersistentDeviceArena *lane_arena) {
  DngDeviceImage result;
  const uint32_t pixel_type = image.PixelType();
  const bool eight_bit = pixel_type == ttByte;
  // Values unconverted; the SDK PixelRange travels as pixel_range.
  DngStorageType storage;
  if (!dng_opcode_gpu_storage_of(pixel_type, storage)) {
    std::fprintf(stderr,
                 "[OpcodeGpu] upload: expected pixel type ttByte, ttShort, ttLong or ttFloat (%u, "
                 "%u, %u, %u), got %u\n",
                 static_cast<unsigned>(ttByte), static_cast<unsigned>(ttShort),
                 static_cast<unsigned>(ttLong), static_cast<unsigned>(ttFloat),
                 static_cast<unsigned>(pixel_type));
    return result;
  }
  const dng_rect bounds = image.Bounds();
  const uint32_t planes = image.Planes();
  if (bounds.IsEmpty() || planes == 0) {
    std::fprintf(stderr,
                 "[OpcodeGpu] upload: expected a non-empty image, got bounds (t=%d,l=%d,b=%d,r=%d) "
                 "with %u planes\n",
                 static_cast<int>(bounds.t), static_cast<int>(bounds.l), static_cast<int>(bounds.b),
                 static_cast<int>(bounds.r), static_cast<unsigned>(planes));
    return result;
  }
  const int width = static_cast<int>(bounds.W());
  const int height = static_cast<int>(bounds.H());
  const size_t row_elements = static_cast<size_t>(width) * planes;
  // The tile stays acquired until upload() has copied it.
  const dng_const_tile_buffer tile(image, bounds);
  if (tile.fPlanes != planes || tile.fColStep != static_cast<int32>(planes) ||
      tile.fPlaneStep != 1 || tile.fRowStep < static_cast<int32>(row_elements)) {
    std::fprintf(stderr,
                 "[OpcodeGpu] upload: expected interleaved rows (col step %u, plane step 1, row "
                 "step >= %zu), got col step %d, plane step %d, row step %d\n",
                 static_cast<unsigned>(planes), row_elements, static_cast<int>(tile.fColStep),
                 static_cast<int>(tile.fPlaneStep), static_cast<int>(tile.fRowStep));
    return result;
  }
  const void *data = tile.ConstPixel(bounds.t, bounds.l, 0);
  const int dimensions = planes == 1 ? 2 : 3;
  if (eight_bit) {
    // Values 0..255 are widened as they are (pixel_range 255), not scaled to 16 bits.
    const halide_dimension_t shape[3] = {{0, width, static_cast<int32_t>(planes), 0},
                                         {0, height, static_cast<int32_t>(row_elements), 0},
                                         {0, static_cast<int32_t>(planes), 1, 0}};
    upload.stage_widened(lane_arena, static_cast<const uint8_t *>(data),
                          static_cast<size_t>(tile.fRowStep), row_elements,
                          static_cast<uint32_t>(height), dimensions, shape);
  } else {
    const size_t element_bytes = dng_opcode_gpu_storage_bytes(storage);
    const halide_dimension_t shape[3] = {{0, width, static_cast<int32_t>(planes), 0},
                                         {0, height, tile.fRowStep, 0},
                                         {0, static_cast<int32_t>(planes), 1, 0}};
    const size_t row_stride_bytes = static_cast<size_t>(tile.fRowStep) * element_bytes;
    const size_t pixel_bytes =
        row_stride_bytes * static_cast<size_t>(height - 1) + row_elements * element_bytes;
    upload.stage(lane_arena, data, row_stride_bytes, static_cast<uint32_t>(height), dimensions,
                 shape, pixel_bytes, storageHalideType(storage));
  }
  const int rc = upload.upload();
  if (rc != 0) {
    std::fprintf(stderr,
                 "[OpcodeGpu] upload of %dx%dx%u (pixel type %u) failed: Halide rc=%d "
                 "(expected 0)\n",
                 width, height, static_cast<unsigned>(planes), static_cast<unsigned>(pixel_type),
                 rc);
    return result;
  }
  result.buf = upload.kernel_buffer().raw_buffer();
  result.bounds = bounds;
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
