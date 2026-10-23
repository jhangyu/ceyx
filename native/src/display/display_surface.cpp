// display_surface.cpp — platform-independent half of the display surface:
// handle bookkeeping, per-surface locking, resize, and the GPU test pattern.

#include <cstdint>
#include <mutex>
#include <new>

#include "ceyx_display_surface.h"
#include "display_surface_backend.h"

namespace ceyx::display {
namespace {

// Largest edge accepted; matches the 16384 texture limit of every engine
// backend Flutter uses for external textures.
constexpr int32_t kMaximumEdge = 16384;

struct Surface {
  std::mutex lock;
  int32_t width = 0;
  int32_t height = 0;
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

uint32_t pack_colour(const uint8_t rgba[4], int32_t pixel_format) {
  const uint8_t first = pixel_format == kCeyxDisplayPixelFormatBgra8 ? rgba[2] : rgba[0];
  const uint8_t third = pixel_format == kCeyxDisplayPixelFormatBgra8 ? rgba[0] : rgba[2];
  // Little-endian word: byte 0 is the first channel in memory.
  return static_cast<uint32_t>(first) | (static_cast<uint32_t>(rgba[1]) << 8) |
         (static_cast<uint32_t>(third) << 16) | (static_cast<uint32_t>(rgba[3]) << 24);
}

// Eight bands of whole rows. Each band starts as one seeded pixel and doubles
// by copying its already-filled prefix forward, so the pixels are produced by
// GPU copies; the CPU writes eight words.
CopyProgram build_test_pattern(int32_t width, int32_t height, int32_t pixel_format) {
  CopyProgram program;
  const uint64_t row_bytes = static_cast<uint64_t>(width) * 4;
  program.scratch_bytes = row_bytes * static_cast<uint64_t>(height);
  struct Band {
    uint64_t start;
    uint64_t bytes;
  };
  std::vector<Band> bands;
  for (int band = 0; band < 8; ++band) {
    const uint64_t first_row = static_cast<uint64_t>(height) * band / 8;
    const uint64_t end_row = static_cast<uint64_t>(height) * (band + 1) / 8;
    if (end_row == first_row) continue;
    bands.push_back({first_row * row_bytes, (end_row - first_row) * row_bytes});
    program.seeds.push_back({first_row * row_bytes, pack_colour(kTestPatternColours[band], pixel_format)});
  }
  for (uint64_t filled = 4;; filled *= 2) {
    std::vector<CopyRegion> step;
    for (const Band &band : bands) {
      if (filled >= band.bytes) continue;
      const uint64_t size = filled * 2 <= band.bytes ? filled : band.bytes - filled;
      step.push_back({band.start, band.start + filled, size});
    }
    if (step.empty()) break;
    program.steps.push_back(std::move(step));
  }
  return program;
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
  surface->width = width;
  surface->height = height;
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
  if (width == surface->width && height == surface->height) return kCeyxDisplayOk;
  ceyx::display::BackendSurface *replacement = nullptr;
  const int32_t result = ceyx::display::backend_create(width, height, &replacement);
  if (result != kCeyxDisplayOk) return result;
  ceyx::display::backend_destroy(surface->backend);
  surface->backend = replacement;
  surface->width = width;
  surface->height = height;
  ++surface->generation;
  return kCeyxDisplayOk;
}

int32_t ceyx_display_surface_acquire_for_write(void *surface_pointer,
                                               CeyxDisplayWriteTarget *target_out) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr || target_out == nullptr) return kCeyxDisplayInvalidArgument;
  std::lock_guard<std::mutex> guard(surface->lock);
  return ceyx::display::backend_acquire_for_write(surface->backend, target_out);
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
  handle_out->width = surface->width;
  handle_out->height = surface->height;
  handle_out->generation = surface->generation;
  return result;
}

int32_t ceyx_display_surface_fill_test_pattern(void *surface_pointer) {
  auto *surface = static_cast<Surface *>(surface_pointer);
  if (surface == nullptr) return kCeyxDisplayInvalidArgument;
  std::lock_guard<std::mutex> guard(surface->lock);
  const ceyx::display::CopyProgram program = ceyx::display::build_test_pattern(
      surface->width, surface->height, ceyx::display::backend_pixel_format(surface->backend));
  return ceyx::display::backend_run_copy_program(surface->backend, program);
}

}  // extern "C"
