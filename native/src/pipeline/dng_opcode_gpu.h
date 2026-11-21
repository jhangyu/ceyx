// The GPU opcode module: DNG SDK opcode lists applied to an image that lives
// on the device, byte-identical to the SDK's CPU Apply (design:
// docs/logs/2026-10-25/OL3_GPU_DESIGN.md). One module for every opcode list:
// OpcodeList3 now; OpcodeList2 and OpcodeList1 reuse the same runner and the
// same family kernels later.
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

#include "HalideBuffer.h"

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
  uint32_t pixel_range = 65535;
  uint32_t source_pixel_type = ttShort;
};

// The current device image of an opcode list run, and every buffer its steps
// allocated (never moved, freed with the chain). The seed buffer is not owned:
// it must outlive the chain.
class DngDeviceOpcodeChain {
 public:
  explicit DngDeviceOpcodeChain(const DngDeviceImage &seed) : current_(seed) {}
  DngDeviceOpcodeChain(const DngDeviceOpcodeChain &) = delete;
  DngDeviceOpcodeChain &operator=(const DngDeviceOpcodeChain &) = delete;

  const DngDeviceImage &current() const { return current_; }
  // A new device-only buffer owned by the chain (2-D for one plane, else
  // interleaved 3-D); nullptr (with a stderr message) when the device
  // allocation fails.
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
  std::list<Halide::Runtime::Buffer<void>> owned_;
  std::list<std::shared_ptr<void>> held_;
};

// Applies `list` to the chain's image in list order with the SDK's
// dng_opcode_list::Apply semantics (AboutToApply may skip an opcode or throw
// a dng_exception, which propagates). Returns false, with a stderr message
// naming the opcode, when a step fails or has no GPU implementation.
bool dng_opcode_gpu_apply_list(dng_host &host, dng_negative &negative,
                               const dng_opcode_list &list, DngDeviceOpcodeChain &chain);

// Stderr message "<opcode> has no GPU implementation"; returns false. Body of
// every family entry point that is not implemented yet.
bool dng_opcode_gpu_unimplemented(const dng_opcode &opcode);

// SDK name of an opcode ID (for messages).
const char *dng_opcode_gpu_name(uint32_t opcode_id);

// The SDK's uint16 -> float pixel-buffer conversion for an image of pixel
// range 65535 (SDK RefCopyArea16_R32, run through the SDK's own bottleneck
// function), as a table for the kernels (generators/sdk_f32_exact.h; the
// float -> uint16 store is computed in the kernels, f32_to_u16_sdk_store):
//   u16_to_f32[u]          float bits of the value the SDK reads for u
// Built once per process; never changes.
struct DngOpcodeGpuConversionTables {
  uint32_t u16_to_f32[65536];
};
const DngOpcodeGpuConversionTables &dng_opcode_gpu_conversion_tables();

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

// One host-to-device upload of a host 8- or 16-bit image into a new chain-owned
// uint16 buffer (an 8-bit image is widened unscaled, pixel_range 255,
// source_pixel_type ttByte; counted as a host-to-device transfer). Returns the device image, or
// one with buf == nullptr on failure (stderr message).
class dng_image;
DngDeviceImage dng_opcode_gpu_upload(const dng_image &image, DngDeviceOpcodeChain &owner);

// One device-to-host copy of a uint16 `image` (any other storage type fails
// with a stderr message) into rows
// `row_step_elements` apart (counted as a device-to-host transfer). Harness and
// the post-OpcodeList3 host Stage3 only, never inside an opcode list run.
bool dng_opcode_gpu_copy_to_host(const DngDeviceImage &image, uint16_t *dst_interleaved,
                                 int32_t row_step_elements);

#endif  // DNG_OPCODE_GPU_H_
