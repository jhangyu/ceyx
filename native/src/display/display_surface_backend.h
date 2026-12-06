// display_surface_backend.h — the per-GPU-API half of a display surface, and
// the native producer entry that writes a decoded frame into a surface.
//
// Exactly one backend is compiled per platform: Metal on Apple, Vulkan
// elsewhere (the GPU API Halide decodes with there). The shared half
// (display_surface.cpp) owns locking, sizing, argument checks and the test
// pattern; a backend only allocates the shareable image and runs the GPU copy
// into it.

#ifndef CEYX_DISPLAY_SURFACE_BACKEND_H
#define CEYX_DISPLAY_SURFACE_BACKEND_H

#include <cstdint>

#include "HalideRuntime.h"
#include "ceyx_display_surface.h"

namespace ceyx {

// Writes a Halide device buffer into `surface` with ONE GPU copy (Metal blit
// buffer -> texture, Vulkan vkCmdCopyBufferToImage); no pixel touches the CPU.
// Preconditions:
//   * `surface` came from ceyx_display_surface_create and is bound (Android);
//     it is acquired for write here if it is not already, and stays acquired:
//     the caller presents it.
//   * `rgba_device_buffer` is uint8, 3 dimensions, interleaved: x (extent =
//     surface frame width, stride 4), y (extent = surface frame height, stride
//     width*4), c (extent 4, stride 1). It lands in the top-left of the
//     backing image, which may be larger (ceyx_display_surface_resize). Bytes are in the surface's pixel order
//     (CeyxDisplayWriteTarget.pixel_format).
//   * The buffer's device side is current (not host-dirty), lives on the
//     Halide GPU device interface (dng_halide_gpu_device_interface), and is a
//     whole device allocation, not a crop: the Vulkan runtime reports no crop
//     offset. Its device writes were issued on this thread or have completed.
// Returns a kCeyxDisplay* result code.
int32_t display_surface_write_from_device_buffer(void *surface,
                                                 halide_buffer_t *rgba_device_buffer);

}  // namespace ceyx

namespace ceyx::display {

struct BackendSurface;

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
// Copies `rgba_device_buffer` (already checked against the surface frame by
// the shared half) into the top-left of the image, at the buffer's extent,
// and leaves the image acquired for write.
int32_t backend_write_from_device_buffer(BackendSurface *surface,
                                         halide_buffer_t *rgba_device_buffer);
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
