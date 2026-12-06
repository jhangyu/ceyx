// ceyx_display_surface.h — native-owned GPU display surface shown through a
// Flutter external texture.
//
// One surface is one shareable GPU image that lives on the ceyx GPU device
// (the device Halide decodes on) and that the display engine samples without
// a copy. The producer writes it with GPU commands, presents it, and the
// platform plugin hands it to the engine's texture registrar.
//
// Lifecycle (the same on every platform):
//   create -> [plugin binds the surface to a Flutter texture]
//          -> acquire_for_write -> GPU writes -> present -> (repeat)
//          -> [plugin unregisters the texture] -> release
//
// The surface memory comes from each operating system's GPU sharing API. These
// are adapters with one observable behaviour ("GPU writes an image the display
// engine samples"):
//   macOS   IOSurface-backed CVPixelBuffer (32BGRA) + Metal texture over it
//   Windows D3D11 texture with a shared NT handle, imported into Vulkan
//   Linux   Vulkan image memory exported as an opaque file descriptor, imported
//           into the engine's OpenGL context by the plugin
//   Android AHardwareBuffer dequeued from an ImageWriter by the plugin and
//           imported into Vulkan
// On Android the buffer comes from the engine-facing image queue, so a surface
// only becomes writable once the plugin has bound it (the Dart helper always
// binds in its create call, so callers see the same sequence everywhere).
//
// Thread safety: every entry point takes the surface's own lock. A surface
// must not be released while a Flutter texture still references it.

#ifndef CEYX_DISPLAY_SURFACE_H
#define CEYX_DISPLAY_SURFACE_H

#include <stdint.h>

#include "ceyx_ffi_export.h"

#ifdef __cplusplus
extern "C" {
#endif

// Result codes. Stable values; append only.
enum {
  kCeyxDisplayOk = 0,
  kCeyxDisplayInvalidArgument = -1,
  kCeyxDisplayNoGpuDevice = -2,
  kCeyxDisplayMissingGpuCapability = -3,
  kCeyxDisplayAllocationFailed = -4,
  kCeyxDisplayGpuSubmissionFailed = -5,
  kCeyxDisplayNotBound = -6,
};

// Byte order of one pixel in the surface memory. The surface reports it; the
// producer writes that order. It is a property of the platform's texture API,
// not a behaviour switch.
enum {
  kCeyxDisplayPixelFormatRgba8 = 1,
  kCeyxDisplayPixelFormatBgra8 = 2,
};

// What a producer needs to write the surface with GPU commands on the ceyx
// GPU device. `gpu_image` is an id<MTLTexture> (Metal) or a VkImage (Vulkan)
// in VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, owned by this queue family until
// present. Valid until the next present, resize or release. `width`/`height`
// are the frame extent: the producer writes the top-left width x height of
// the image, which may be larger.
typedef struct {
  uint64_t gpu_image;
  int32_t width;
  int32_t height;
  int32_t pixel_format;
} CeyxDisplayWriteTarget;

// What the platform plugin hands to the engine. `handle` is:
//   macOS   CVPixelBufferRef (not retained for the caller)
//   Windows shared NT HANDLE (owned by the surface; valid until a replacing resize or release)
//   Linux   a NEW opaque file descriptor per call (the caller owns it)
// `width`/`height` are the backing image extent (not the frame extent).
// `generation` changes whenever the backing memory changes (a resize that
// does not fit), so a plugin can tell when to re-import. `device_uuid`/`driver_uuid` identify the
// GPU the memory lives on (zero on macOS, where IOSurface is cross-device).
typedef struct {
  uint64_t handle;
  uint64_t allocation_size;
  int32_t width;
  int32_t height;
  int32_t pixel_format;
  uint32_t generation;
  uint8_t device_uuid[16];
  uint8_t driver_uuid[16];
} CeyxDisplayEngineHandle;

CEYX_FFI_EXPORT int32_t ceyx_display_surface_create(int32_t width,
                                                    int32_t height,
                                                    void **surface_out);
// Sets the frame extent. When it fits the backing image, the image (and its
// engine handle) stays and only the frame extent changes; otherwise the image
// is replaced by one of exactly width x height (new handle, new generation).
// So the engine opens one handle per replacement, not per frame: a caller
// that reuses a surface for successive frames keeps one handle.
CEYX_FFI_EXPORT int32_t ceyx_display_surface_resize(void *surface,
                                                    int32_t width,
                                                    int32_t height);
CEYX_FFI_EXPORT int32_t ceyx_display_surface_acquire_for_write(
    void *surface, CeyxDisplayWriteTarget *target_out);
// Waits for every GPU write since acquire_for_write and hands the image to
// the display engine. The plugin then tells the engine a frame is available.
CEYX_FFI_EXPORT int32_t ceyx_display_surface_present(void *surface);
CEYX_FFI_EXPORT void ceyx_display_surface_release(void *surface);
CEYX_FFI_EXPORT int32_t ceyx_display_surface_engine_handle(
    void *surface, CeyxDisplayEngineHandle *handle_out);
// Writes eight horizontal colour bands (red, green, blue, white, black, cyan,
// magenta, yellow from top to bottom): uploads them into a Halide device buffer
// and writes it with the same one-copy device-buffer write a decode uses, then
// leaves the surface acquired: the caller presents it. Used to prove the
// display path end to end.
CEYX_FFI_EXPORT int32_t ceyx_display_surface_fill_test_pattern(void *surface);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // CEYX_DISPLAY_SURFACE_H
