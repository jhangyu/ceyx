// The GPU opcode module: DNG SDK opcode lists applied to an image that lives
// on the device, byte-identical to the SDK's CPU Apply (design:
// docs/logs/2026-10-25/OL3_GPU_DESIGN.md). One module for every opcode list, run through
// dng_opcode_gpu_apply_list: OpcodeList3 from dng_pipeline.cpp, any list from
// the harness dng_opcode_gpu_run_list_on_image.
//
// There is no host fallback: an opcode the GPU cannot apply is a decode error.
// The chain's buffers are device-only (host == nullptr), so no step can copy
// pixels back to the host by accident.
#ifndef DNG_OPCODE_GPU_H_
#define DNG_OPCODE_GPU_H_

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <vector>

#include "HalideBuffer.h"
#include "dng_pixel_range.h"

#include <dng_rect.h>
#include <dng_tag_types.h>

class dng_area_spec;
class dng_host;
class dng_negative;
class dng_opcode;
class dng_opcode_list;

// The element type of a device image's buffer.
enum class DngStorageType : uint32_t { kUint16, kUint32, kFloat32 };

// Bytes per element of `type`.
size_t dng_opcode_gpu_storage_bytes(DngStorageType type);

// A device image as the SDK sees a dng_image. One plane is a 2-D buffer
// (dim 0 = x, dim 1 = y); other plane counts are interleaved 3-D (dim 0 = x
// with stride `planes`, dim 1 = y, dim 2 = plane). `bounds` is the SDK image
// bounds. Every chain buffer starts at the bounds' top-left pixel (buffer
// coordinate = SDK coordinate - bounds origin; TrimBounds re-origins to 0,0).
// `pixel_range` is 255 for a widened 8-bit seed and 65535 otherwise;
// `source_pixel_type` is the SDK pixel type (ttByte | ttShort | ...) of the
// Stage 1 image the buffer derives from.
struct DngDeviceImage {
  halide_buffer_t *buf = nullptr;
  dng_rect bounds;
  uint32_t planes = 0;
  DngStorageType storage_type = DngStorageType::kUint16;
  uint32_t pixel_range = kSdkPixelRange16;
  uint32_t source_pixel_type = ttShort;
};

namespace ceyx {
struct DeviceSourceUpload;
class RawPersistentDeviceArena;
}  // namespace ceyx

// The current device image of an opcode list run, and every buffer its steps
// allocated (never moved, live until the chain ends). The seed buffer is not
// owned: it must outlive the chain. A chain is created, used and destroyed on
// one decode lane (thread).
class DngDeviceOpcodeChain {
 public:
  explicit DngDeviceOpcodeChain(const DngDeviceImage &seed) : current_(seed) {}
  // Detaches every buffer bound to an arena opcode chain slot, so the next
  // chain on this lane reuses the slot's device memory.
  ~DngDeviceOpcodeChain();
  DngDeviceOpcodeChain(const DngDeviceOpcodeChain &) = delete;
  DngDeviceOpcodeChain &operator=(const DngDeviceOpcodeChain &) = delete;

  const DngDeviceImage &current() const { return current_; }
  // A new device-only buffer owned by the chain (2-D for one plane, else
  // interleaved 3-D). Its device memory is an opcode chain slot of the lane's
  // persistent device arena (RawPersistentDeviceArena::bind_opcode_chain_slot),
  // reused by later decodes on the lane: a steady-state decode allocates no
  // new device memory. Only a lane the arena serves no arena to (its
  // documented no-arena answer: no GPU device, a lane over the lane budget)
  // gets a device_malloc of its own. nullptr (with a stderr message naming
  // the size) when the slot bind or the allocation fails.
  halide_buffer_t *allocate(int width, int height, int planes,
                            DngStorageType storage_type = DngStorageType::kUint16);
  // `next.buf` must be the seed, or a buffer from allocate().
  void replace(const DngDeviceImage &next) { current_ = next; }
  // Keeps a step's kernel inputs (parameter buffers and their host data)
  // alive with the chain: kernels run asynchronously, so a step must not free
  // what the GPU may still be reading.
  void hold(std::shared_ptr<void> resource) { held_.push_back(std::move(resource)); }

 private:
  DngDeviceImage current_;
  // The lane's arena, taken at the first allocate (nullptr until then, or
  // when the arena gives the lane none).
  ceyx::RawPersistentDeviceArena *arena_ = nullptr;
  bool arena_queried_ = false;
  std::list<Halide::Runtime::Buffer<void>> owned_;
  std::list<std::shared_ptr<void>> held_;
};

// Applies `list` to the chain's image in list order with the SDK's
// dng_opcode_list::Apply semantics (AboutToApply may skip an opcode or throw
// a dng_exception, which propagates). Returns false, with a stderr message
// naming the opcode, when a step fails or has no GPU implementation.
bool dng_opcode_gpu_apply_list(dng_host &host, dng_negative &negative,
                               const dng_opcode_list &list, DngDeviceOpcodeChain &chain);

// Device memory admission (dng_pipeline_probe_output_size, before any pixel
// exists): what the step of `opcode` (the dispatch in
// dng_opcode_gpu_apply_list) would keep on the device until the chain ends if
// it ran on `image` (image.buf is not read). One dispatch with
// dng_opcode_gpu_apply_list: every family has a step and a size function, and
// both read the family's own plan of the step. Sets `chain_images` to the
// number of DngDeviceOpcodeChain::allocate images at the input's extent,
// planes and storage (the warps, TrimBounds and the bad-pixel opcodes; a
// smaller image counts as a full one) and appends the byte length of every
// other buffer the step uploads to `sizes` (tables and parameters unrounded,
// smaller chain buffers as dng_opcode_gpu_chain_buffer_bytes). A step that
// would modify no pixel, or an optional unknown opcode, adds nothing; a
// required unknown opcode throws as the step does. False with a stderr message
// when a size cannot be computed.
bool dng_opcode_gpu_device_buffer_sizes(dng_host &host, dng_negative &negative,
                                        dng_opcode &opcode, const DngDeviceImage &image,
                                        uint32_t &chain_images, std::vector<uint64_t> &sizes);

// Device bytes DngDeviceOpcodeChain::allocate(width, height, planes,
// storage_type) holds: the arena opcode chain slot, rounded up to the arena
// alignment.
uint64_t dng_opcode_gpu_chain_buffer_bytes(int width, int height, int planes,
                                           DngStorageType storage_type);

// True when a family step on `image` runs its _f32 kernels (a float image);
// those never read the 16-bit load table, so it is never copied to the device.
bool dng_opcode_gpu_runs_float_kernels(const DngDeviceImage &image);

// Stderr message "<opcode> has no GPU implementation"; returns false. Body of
// every family entry point that is not implemented yet.
bool dng_opcode_gpu_unimplemented(const dng_opcode &opcode);

// SDK name of an opcode ID (for messages).
const char *dng_opcode_gpu_name(uint32_t opcode_id);

// The kernel scalars of a dng_area_spec on a device image
// (generators/dng_area_spec_expr.h), from the SDK's dng_area_spec::Overlap in
// buffer coordinates. Returns false when the opcode touches no pixel (empty
// overlap or no plane in range): the step is then a no-op, as in the SDK.
struct DngAreaSpecArgs {
  int32_t top = 0, left = 0, bottom = 0, right = 0;
  int32_t plane_begin = 0, plane_end = 0;
  int32_t row_pitch = 1, col_pitch = 1;
  int32_t row_index0 = 0, col_index0 = 0;
};
bool dng_opcode_gpu_area_args(const dng_area_spec &spec, const DngDeviceImage &image,
                              DngAreaSpecArgs &args);

// Device storage of an SDK pixel type: ttByte (widened) and ttShort ->
// uint16, ttLong -> uint32, ttFloat -> float32; false for any other type.
bool dng_opcode_gpu_storage_of(uint32_t pixel_type, DngStorageType &storage);

// True when the SDK's Stage 2 for a source of this pixel type is float32
// (ttLong and ttFloat sources; dng_negative.cpp DoBuildStage2). The one rule
// shared by the device linearize and the device memory admission probe.
bool dng_pixel_type_has_float32_stage2(uint32_t pixel_type);

// The Stage 4 kernels' source scale for a Stage 3 device image: 1.0f for
// float32 storage (the SDK reads a float Stage 3 unscaled, dng_render.cpp),
// 1 / pixel_range for uint16. Any other storage (uint32, or uint16 with pixel
// range 0) is a caller defect: stderr message naming it, then abort.
float dng_opcode_gpu_stage4_source_scale(const DngDeviceImage &image);

// The one staging body of every host dng_image upload (the device Stage 2
// seed, the OpcodeList3 Stage 3 image, the harness): the full bounds of
// `image` (interleaved tile, the SDK's dng_simple_image layout) through
// `upload`, whose memory mode picks the lane's region (`lane_arena`) or owned
// memory (`lane_arena` unused). Storage per dng_opcode_gpu_storage_of (an
// 8-bit image is widened unscaled), values unconverted; pixel_range is the
// image's SDK PixelRange() and source_pixel_type its pixel type. Transfers as
// DeviceSourceUpload counts them. Returns the device image (buf =
// upload.kernel_buffer()), or one with buf == nullptr on failure (stderr
// message naming the expected and actual value).
class dng_image;
DngDeviceImage dng_opcode_gpu_upload_into(const dng_image &image, ceyx::DeviceSourceUpload &upload,
                                          ceyx::RawPersistentDeviceArena *lane_arena);

// dng_opcode_gpu_upload_into through an owning-mode upload that the chain
// `owner` holds (owned memory: the upload may run while Stage 3 holds the
// lane's upload region).
DngDeviceImage dng_opcode_gpu_upload(const dng_image &image, DngDeviceOpcodeChain &owner);

// One device-to-host copy of `image` into rows `row_step_elements` apart
// (counted as a device-to-host transfer); the destination element type must
// be the image's storage type (else a stderr message and false). Harness and
// the post-OpcodeList3 host Stage3 only, never inside an opcode list run.
bool dng_opcode_gpu_copy_to_host(const DngDeviceImage &image, uint16_t *dst_interleaved,
                                 int32_t row_step_elements);
bool dng_opcode_gpu_copy_to_host(const DngDeviceImage &image, float *dst_interleaved,
                                 int32_t row_step_elements);

#endif  // DNG_OPCODE_GPU_H_
