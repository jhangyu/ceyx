// display_surface.cpp — platform-independent half of the display surface:
// handle bookkeeping, per-surface locking, resize, the write from a Halide
// device buffer, and the test pattern.

#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "ceyx_display_surface.h"
#include "display_surface_backend.h"
#include "dng_halide_device.h"

namespace ceyx::display {
namespace {

// Largest edge accepted; matches the 16384 texture limit of every engine
// backend Flutter uses for external textures.
constexpr int32_t kMaximumEdge = 16384;

struct Surface {
  std::mutex lock;
  // The frame extent: the top-left width x height of the backing image.
  int32_t width = 0;
  int32_t height = 0;
  // The backing image extent; it changes (with the engine handle) only when a
  // resize does not fit.
  int32_t texture_width = 0;
  int32_t texture_height = 0;
  uint32_t generation = 0;
  BackendSurface *backend = nullptr;
};

bool edge_is_valid(int32_t edge) { return edge > 0 && edge <= kMaximumEdge; }

// Colours as R, G, B, A bytes.
constexpr uint8_t kTestPatternColours[8][4] = {
    {255, 0, 0, 255},   {0, 255, 0, 255},   {0, 0, 255, 255},
    {255, 255, 255, 255}, {0, 0, 0, 255},   {0, 255, 255, 255},
    {255, 0, 255, 255}, {255, 255, 0, 255},
};

// Eight bands of whole rows in the surface's pixel order.
std::vector<uint8_t> build_test_pattern(int32_t width, int32_t height, int32_t pixel_format) {
  const size_t row_bytes = static_cast<size_t>(width) * 4;
  std::vector<uint8_t> pixels(row_bytes * static_cast<size_t>(height));
  const bool blue_first = pixel_format == kCeyxDisplayPixelFormatBgra8;
  for (int band = 0; band < 8; ++band) {
    const uint8_t *rgba = kTestPatternColours[band];
    const uint8_t pixel[4] = {blue_first ? rgba[2] : rgba[0], rgba[1],
                              blue_first ? rgba[0] : rgba[2], rgba[3]};
    const size_t first_byte = row_bytes * (static_cast<size_t>(height) * band / 8);
    const size_t end_byte = row_bytes * (static_cast<size_t>(height) * (band + 1) / 8);
    for (size_t offset = first_byte; offset < end_byte; offset += 4) {
      std::memcpy(pixels.data() + offset, pixel, 4);
    }
  }
  return pixels;
}

// The layout display_surface_write_from_device_buffer accepts (its header).
bool buffer_matches_surface(const halide_buffer_t &buffer, int32_t width, int32_t height) {
  return buffer.dimensions == 3 && buffer.type.code == halide_type_uint &&
         buffer.type.bits == 8 && buffer.dim[0].extent == width &&
         buffer.dim[0].stride == 4 && buffer.dim[1].extent == height &&
         buffer.dim[1].stride == width * 4 && buffer.dim[2].extent == 4 &&
         buffer.dim[2].stride == 1;
}

}  // namespace

int32_t attach_platform_buffer(void *surface_pointer, void *platform_buffer) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr || platform_buffer == nullptr) return kCeyxDisplayInvalidArgument;
  std::lock_guard<std::mutex> guard(surface->lock);
  const int32_t result = backend_attach_platform_buffer(surface->backend, platform_buffer);
  if (result == kCeyxDisplayOk) ++surface->generation;
  return result;
}

}  // namespace ceyx::display

int32_t ceyx::display_surface_write_from_device_buffer(void *surface_pointer,
                                                       halide_buffer_t *rgba_device_buffer) {
  auto *surface = static_cast<display::Surface *>(surface_pointer);
  if (surface == nullptr || rgba_device_buffer == nullptr || rgba_device_buffer->device == 0 ||
      rgba_device_buffer->host_dirty() ||
      rgba_device_buffer->device_interface != dng_halide_gpu_device_interface()) {
    return kCeyxDisplayInvalidArgument;
  }
  std::lock_guard<std::mutex> guard(surface->lock);
  if (!display::buffer_matches_surface(*rgba_device_buffer, surface->width, surface->height)) {
    return kCeyxDisplayInvalidArgument;
  }
  // Orders the copy after this thread's pending kernels on the buffer.
  if (halide_device_sync(nullptr, rgba_device_buffer) != 0) return kCeyxDisplayGpuSubmissionFailed;
  return display::backend_write_from_device_buffer(surface->backend, rgba_device_buffer);
}

using ceyx::display::Surface;

extern "C" {

int32_t ceyx_display_surface_create(int32_t width, int32_t height, void **surface_out) {
  if (surface_out == nullptr || !ceyx::display::edge_is_valid(width) ||
      !ceyx::display::edge_is_valid(height)) {
    return kCeyxDisplayInvalidArgument;
  }
  *surface_out = nullptr;
  auto *surface = new (std::nothrow) Surface();
  if (surface == nullptr) return kCeyxDisplayAllocationFailed;
  const int32_t result = ceyx::display::backend_create(width, height, &surface->backend);
  if (result != kCeyxDisplayOk) {
    delete surface;
    return result;
  }
  surface->width = surface->texture_width = width;
  surface->height = surface->texture_height = height;
  *surface_out = surface;
  return kCeyxDisplayOk;
}

int32_t ceyx_display_surface_resize(void *surface_pointer, int32_t width, int32_t height) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr || !ceyx::display::edge_is_valid(width) ||
      !ceyx::display::edge_is_valid(height)) {
    return kCeyxDisplayInvalidArgument;
  }
  std::lock_guard<std::mutex> guard(surface->lock);
  if (width > surface->texture_width || height > surface->texture_height) {
    ceyx::display::BackendSurface *replacement = nullptr;
    const int32_t result = ceyx::display::backend_create(width, height, &replacement);
    if (result != kCeyxDisplayOk) return result;
    ceyx::display::backend_destroy(surface->backend);
    surface->backend = replacement;
    surface->texture_width = width;
    surface->texture_height = height;
    ++surface->generation;
  }
  surface->width = width;
  surface->height = height;
  return kCeyxDisplayOk;
}

int32_t ceyx_display_surface_acquire_for_write(void *surface_pointer,
                                               CeyxDisplayWriteTarget *target_out) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr || target_out == nullptr) return kCeyxDisplayInvalidArgument;
  std::lock_guard<std::mutex> guard(surface->lock);
  const int32_t result = ceyx::display::backend_acquire_for_write(surface->backend, target_out);
  target_out->width = surface->width;
  target_out->height = surface->height;
  return result;
}

int32_t ceyx_display_surface_present(void *surface_pointer) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr) return kCeyxDisplayInvalidArgument;
  std::lock_guard<std::mutex> guard(surface->lock);
  return ceyx::display::backend_present(surface->backend);
}

void ceyx_display_surface_release(void *surface_pointer) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr) return;
  ceyx::display::backend_destroy(surface->backend);
  delete surface;
}

int32_t ceyx_display_surface_engine_handle(void *surface_pointer,
                                           CeyxDisplayEngineHandle *handle_out) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr || handle_out == nullptr) return kCeyxDisplayInvalidArgument;
  std::lock_guard<std::mutex> guard(surface->lock);
  *handle_out = CeyxDisplayEngineHandle{};
  const int32_t result = ceyx::display::backend_engine_handle(surface->backend, handle_out);
  handle_out->width = surface->texture_width;
  handle_out->height = surface->texture_height;
  handle_out->generation = surface->generation;
  return result;
}

int32_t ceyx_display_surface_fill_test_pattern(void *surface_pointer) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr) return kCeyxDisplayInvalidArgument;
  const halide_device_interface_t *device_interface = dng_halide_gpu_device_interface();
  if (device_interface == nullptr) return kCeyxDisplayNoGpuDevice;
  int32_t width = 0;
  int32_t height = 0;
  std::vector<uint8_t> pixels;
  {
    std::lock_guard<std::mutex> guard(surface->lock);
    width = surface->width;
    height = surface->height;
    pixels = ceyx::display::build_test_pattern(
        width, height, ceyx::display::backend_pixel_format(surface->backend));
  }
  // The pattern goes through the same device-buffer write a decode uses.
  halide_dimension_t dimensions[3] = {{0, width, 4}, {0, height, width * 4}, {0, 4, 1}};
  halide_buffer_t buffer{};
  buffer.host = pixels.data();
  buffer.type = halide_type_t(halide_type_uint, 8);
  buffer.dimensions = 3;
  buffer.dim = dimensions;
  buffer.set_host_dirty(true);
  if (halide_copy_to_device(nullptr, &buffer, device_interface) != 0) {
    halide_device_free(nullptr, &buffer);
    return kCeyxDisplayGpuSubmissionFailed;
  }
  const int32_t result = ceyx::display_surface_write_from_device_buffer(surface, &buffer);
  halide_device_free(nullptr, &buffer);
  return result;
}

}  // extern "C"
