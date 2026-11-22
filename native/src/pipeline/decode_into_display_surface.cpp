// decode_into_display_surface.cpp -- decode straight into a display surface
// (ceyx_decode_into_display_surface, include/ceyx_decode_into.h).
//
// Its own translation unit because it is the one decode entry that links the
// display surface (src/display): the shipping library picks it up from the
// src/ glob, while test executables that compile decode_into.cpp without the
// display code stay linkable.
#include <cstdint>
#include <cstdlib>
#include <utility>

#include "../display/display_surface_backend.h"
#include "ceyx_decode_into.h"
#include "ceyx_ffi_export.h"
#include "ceyx_orient.h"
#include "decode_into.h"
#include "dng_render_params.h"
#include "gpu_segmented_dispatch.h"
#include "gpu_transfer_counters.h"
#include "raw_ffi_api.h"  // kCeyxOutputFormatRgba8
#include "raw_file_router.h"

namespace ceyx {
namespace {

// The display surface as the Stage4 device-frame consumer: one GPU copy of
// the device frame into the surface image (display_surface_backend.h).
int32_t takeFrameIntoDisplaySurface(void *surface, halide_buffer_t *frame) {
  const int32_t result = display_surface_write_from_device_buffer(surface, frame);
  if (result == kCeyxDisplayOk) {
    gpu_transfer_note(GpuTransferKind::kDeviceToDevice, frame->size_in_bytes());
  }
  return result;
}

}  // namespace

DngResult *decodeIntoDisplaySurface(const char *file_path,
                                    int32_t exif_orientation, void *surface) {
  DngResult *result =
      static_cast<DngResult *>(std::calloc(1, sizeof(DngResult)));
  if (!result) return nullptr;

  // Acquiring first gives the surface's extent and pixel order and makes it
  // writable; the write from the device frame needs it acquired anyway.
  CeyxDisplayWriteTarget target{};
  if (surface == nullptr ||
      ceyx_display_surface_acquire_for_write(surface, &target) != kCeyxDisplayOk) {
    result->error_code = kCeyxErrDisplaySurfaceUnavailable;
    return result;
  }

  RawRoute route = kRawRouteUnknown;
  const RawErrorCode route_rc = raw_probe_file(file_path, &route);
  if (route_rc != kRawSuccess) {
    result->error_code = static_cast<int32_t>(route_rc);
    return result;
  }
  int32_t width = 0;
  int32_t height = 0;
  DngProbedHeader probed;
  const int32_t probe_rc =
      probeOutputSize(file_path, /*max_dim=*/0, &width, &height, &probed);
  if (probe_rc != 0) {
    result->error_code = probe_rc;
    return result;
  }
  if (ceyx_orientation_transposes_inline(exif_orientation)) std::swap(width, height);
  result->width = width;
  result->height = height;
  if (width != target.width || height != target.height) {
    result->error_code = kCeyxErrDisplaySurfaceExtentMismatch;
    return result;
  }

  Stage4DeviceFrameConsumer consumer;
  consumer.width = width;
  consumer.height = height;
  consumer.output_blue_first = target.pixel_format == kCeyxDisplayPixelFormatBgra8 ? 1 : 0;
  consumer.context = surface;
  consumer.take_frame = takeFrameIntoDisplaySurface;
  decodeIntoPhase3(file_path, /*max_dim=*/0, route, /*dst=*/nullptr,
                   /*dst_capacity=*/0, exif_orientation, kCeyxOutputFormatRgba8, result,
                   &probed, &consumer);
  result->rgba_data = nullptr;
  return result;
}

}  // namespace ceyx

extern "C" CEYX_FFI_EXPORT DngResult *ceyx_decode_into_display_surface(
    const char *file_path, int32_t exif_orientation, void *surface) {
  // Same reset as the oriented entries: a failure that never reaches Stage4
  // must not read a stale reason.
  dngRenderStage4ResetFailureReason();
  ceyx::gpu_segment_reset_refusal();
  DngResult *result = ceyx::decodeIntoDisplaySurface(file_path, exif_orientation, surface);
  if (result != nullptr) ceyx::mapStage4FailureReason(result);
  return result;
}
