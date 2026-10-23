// display_surface_backend.h — the per-GPU-API half of a display surface.
//
// Exactly one backend is compiled per platform: Metal on Apple, Vulkan
// elsewhere (the GPU API Halide decodes with there). The shared half
// (display_surface.cpp) owns locking, sizing and the test pattern; a backend
// only allocates the shareable image and runs GPU copies into it.

#ifndef CEYX_DISPLAY_SURFACE_BACKEND_H
#define CEYX_DISPLAY_SURFACE_BACKEND_H

#include <cstdint>
#include <vector>

#include "ceyx_display_surface.h"

namespace ceyx::display {

struct BackendSurface;

// A GPU copy program: seed a host-visible scratch buffer with a few 32-bit
// words, run ordered steps of buffer-to-buffer copies inside it (every region
// of one step is independent; steps are ordered), then copy the first
// `height * width * 4` bytes into the surface image as tightly packed rows.
struct CopyRegion {
  uint64_t source_offset;
  uint64_t destination_offset;
  uint64_t size;
};

struct SeedWord {
  uint64_t offset;
  uint32_t value;
};

struct CopyProgram {
  uint64_t scratch_bytes = 0;
  std::vector<SeedWord> seeds;
  std::vector<std::vector<CopyRegion>> steps;
};

// Allocates the shareable image. On Android it allocates nothing: the image
// arrives through backend_attach_platform_buffer.
int32_t backend_create(int32_t width, int32_t height, BackendSurface **out);
void backend_destroy(BackendSurface *surface);
int32_t backend_pixel_format(const BackendSurface *surface);
int32_t backend_acquire_for_write(BackendSurface *surface,
                                  CeyxDisplayWriteTarget *target_out);
int32_t backend_present(BackendSurface *surface);
int32_t backend_engine_handle(BackendSurface *surface,
                              CeyxDisplayEngineHandle *handle_out);
// Runs `program` and leaves the image acquired for write afterwards.
int32_t backend_run_copy_program(BackendSurface *surface,
                                 const CopyProgram &program);
// Imports a platform buffer handed over by the plugin as the surface image.
// Only the Android adapter accepts one (its AHardwareBuffer); every other
// adapter allocates in backend_create and answers kCeyxDisplayInvalidArgument.
int32_t backend_attach_platform_buffer(BackendSurface *surface,
                                       void *platform_buffer);

// Locked entry used by the Android plugin bridge: attaches `platform_buffer`
// to a surface returned by ceyx_display_surface_create.
int32_t attach_platform_buffer(void *surface, void *platform_buffer);

}  // namespace ceyx::display

#endif  // CEYX_DISPLAY_SURFACE_BACKEND_H
