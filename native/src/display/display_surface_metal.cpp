// display_surface_metal.cpp — Metal backend of the display surface (Apple).
//
// Surface memory: an IOSurface-backed CVPixelBuffer in 32BGRA, the format the
// macOS engine imports zero-copy through CVMetalTextureCache
// (FlutterExternalTexture.mm). A Metal texture over the same IOSurface on the
// ceyx device is the GPU write target. Metal is driven through objc_msgSend,
// the same way the rest of this library talks to Metal.

#if defined(__APPLE__)

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <cstring>
#include <new>

#include "display_surface_backend.h"

struct halide_metal_device;
struct halide_metal_command_queue;
extern "C" int halide_metal_acquire_context(void *user_context,
                                            halide_metal_device **device_ret,
                                            halide_metal_command_queue **queue_ret,
                                            bool create);
extern "C" int halide_metal_release_context(void *user_context);
// Exported by libobjc; Halide's Metal runtime wraps its work the same way.
extern "C" void *objc_autoreleasePoolPush(void);
extern "C" void objc_autoreleasePoolPop(void *pool);

namespace ceyx::display {
namespace {

// Values from the macOS SDK Metal headers.
constexpr unsigned long kMetalPixelFormatBgra8Unorm = 80;      // MTLPixelFormat.h
constexpr unsigned long kMetalTextureUsageShaderRead = 0x0001;  // MTLTexture.h
constexpr unsigned long kMetalTextureUsageRenderTarget = 0x0004;
constexpr unsigned long kMetalResourceStorageModeShared = 0;   // MTLResource.h
constexpr unsigned long kMetalCommandBufferStatusCompleted = 4;  // MTLCommandBuffer.h

struct MetalSize {
  unsigned long width, height, depth;
};
struct MetalOrigin {
  unsigned long x, y, z;
};

template <typename Return, typename... Arguments>
Return send(void *receiver, const char *selector, Arguments... arguments) {
  using Function = Return (*)(void *, SEL, Arguments...);
  return reinterpret_cast<Function>(objc_msgSend)(receiver, sel_registerName(selector),
                                                  arguments...);
}

class AutoreleasePool {
 public:
  AutoreleasePool() : pool_(objc_autoreleasePoolPush()) {}
  ~AutoreleasePool() { objc_autoreleasePoolPop(pool_); }

 private:
  void *pool_;
};

// The decode device and this thread's queue. The device lives for the process.
class MetalContext {
 public:
  MetalContext() {
    halide_metal_device *device = nullptr;
    halide_metal_command_queue *queue = nullptr;
    acquired_ = halide_metal_acquire_context(nullptr, &device, &queue, true) == 0;
    device_ = device;
    queue_ = queue;
  }
  ~MetalContext() {
    if (acquired_) halide_metal_release_context(nullptr);
  }
  bool valid() const { return acquired_ && device_ != nullptr && queue_ != nullptr; }
  void *device() const { return device_; }
  void *queue() const { return queue_; }

 private:
  bool acquired_ = false;
  void *device_ = nullptr;
  void *queue_ = nullptr;
};

}  // namespace

struct BackendSurface {
  CVPixelBufferRef pixel_buffer = nullptr;
  void *texture = nullptr;  // id<MTLTexture>, +1
  int32_t width = 0;
  int32_t height = 0;
};

int32_t backend_create(int32_t width, int32_t height, BackendSurface **out) {
  AutoreleasePool pool;
  MetalContext context;
  if (!context.valid()) return kCeyxDisplayNoGpuDevice;

  CFDictionaryRef io_surface_properties = CFDictionaryCreate(
      kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  const void *keys[] = {kCVPixelBufferIOSurfacePropertiesKey, kCVPixelBufferMetalCompatibilityKey};
  const void *values[] = {io_surface_properties, kCFBooleanTrue};
  CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
  CFRelease(io_surface_properties);
  CVPixelBufferRef pixel_buffer = nullptr;
  const CVReturn created = CVPixelBufferCreate(kCFAllocatorDefault, width, height,
                                               kCVPixelFormatType_32BGRA, attributes,
                                               &pixel_buffer);
  CFRelease(attributes);
  if (created != kCVReturnSuccess || pixel_buffer == nullptr) return kCeyxDisplayAllocationFailed;
  IOSurfaceRef io_surface = CVPixelBufferGetIOSurface(pixel_buffer);
  if (io_surface == nullptr) {
    CVPixelBufferRelease(pixel_buffer);
    return kCeyxDisplayAllocationFailed;
  }

  void *descriptor_class = reinterpret_cast<void *>(objc_getClass("MTLTextureDescriptor"));
  void *descriptor = send<void *>(descriptor_class,
                                  "texture2DDescriptorWithPixelFormat:width:height:mipmapped:",
                                  kMetalPixelFormatBgra8Unorm, static_cast<unsigned long>(width),
                                  static_cast<unsigned long>(height), static_cast<BOOL>(NO));
  send<void>(descriptor, "setUsage:", kMetalTextureUsageShaderRead | kMetalTextureUsageRenderTarget);
  void *texture = send<void *>(context.device(), "newTextureWithDescriptor:iosurface:plane:",
                               descriptor, io_surface, 0UL);
  if (texture == nullptr) {
    CVPixelBufferRelease(pixel_buffer);
    return kCeyxDisplayAllocationFailed;
  }
  auto *surface = new (std::nothrow) BackendSurface{pixel_buffer, texture, width, height};
  if (surface == nullptr) {
    send<void>(texture, "release");
    CVPixelBufferRelease(pixel_buffer);
    return kCeyxDisplayAllocationFailed;
  }
  *out = surface;
  return kCeyxDisplayOk;
}

void backend_destroy(BackendSurface *surface) {
  if (surface == nullptr) return;
  send<void>(surface->texture, "release");
  CVPixelBufferRelease(surface->pixel_buffer);
  delete surface;
}

int32_t backend_pixel_format(const BackendSurface *) { return kCeyxDisplayPixelFormatBgra8; }

int32_t backend_attach_platform_buffer(BackendSurface *, void *) {
  return kCeyxDisplayInvalidArgument;
}

int32_t backend_acquire_for_write(BackendSurface *surface, CeyxDisplayWriteTarget *target_out) {
  target_out->gpu_image = reinterpret_cast<uint64_t>(surface->texture);
  target_out->width = surface->width;
  target_out->height = surface->height;
  target_out->pixel_format = kCeyxDisplayPixelFormatBgra8;
  return kCeyxDisplayOk;
}

// Writers wait for their own command buffers (Stage4 and the copy program
// both block until completion), and the IOSurface is shared memory, so there
// is no ownership hand-off left to perform here.
int32_t backend_present(BackendSurface *) { return kCeyxDisplayOk; }

int32_t backend_engine_handle(BackendSurface *surface, CeyxDisplayEngineHandle *handle_out) {
  handle_out->handle = reinterpret_cast<uint64_t>(surface->pixel_buffer);
  handle_out->allocation_size = IOSurfaceGetAllocSize(CVPixelBufferGetIOSurface(surface->pixel_buffer));
  handle_out->pixel_format = kCeyxDisplayPixelFormatBgra8;
  return kCeyxDisplayOk;
}

int32_t backend_run_copy_program(BackendSurface *surface, const CopyProgram &program) {
  AutoreleasePool pool;
  MetalContext context;
  if (!context.valid()) return kCeyxDisplayNoGpuDevice;
  void *scratch = send<void *>(context.device(), "newBufferWithLength:options:",
                               static_cast<unsigned long>(program.scratch_bytes),
                               kMetalResourceStorageModeShared);
  if (scratch == nullptr) return kCeyxDisplayAllocationFailed;
  auto *contents = static_cast<uint8_t *>(send<void *>(scratch, "contents"));
  for (const SeedWord &seed : program.seeds) {
    std::memcpy(contents + seed.offset, &seed.value, sizeof(seed.value));
  }

  void *command_buffer = send<void *>(context.queue(), "commandBuffer");
  if (command_buffer == nullptr) {
    send<void>(scratch, "release");
    return kCeyxDisplayGpuSubmissionFailed;
  }
  // One encoder per step: encoders of one command buffer run in order for
  // hazard-tracked resources, which is the step ordering the program needs.
  for (const auto &step : program.steps) {
    void *encoder = send<void *>(command_buffer, "blitCommandEncoder");
    for (const CopyRegion &region : step) {
      send<void>(encoder, "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:", scratch,
                 static_cast<unsigned long>(region.source_offset), scratch,
                 static_cast<unsigned long>(region.destination_offset),
                 static_cast<unsigned long>(region.size));
    }
    send<void>(encoder, "endEncoding");
  }
  const unsigned long row_bytes = static_cast<unsigned long>(surface->width) * 4;
  void *encoder = send<void *>(command_buffer, "blitCommandEncoder");
  send<void>(encoder,
             "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:"
             "toTexture:destinationSlice:destinationLevel:destinationOrigin:",
             scratch, 0UL, row_bytes, row_bytes * static_cast<unsigned long>(surface->height),
             MetalSize{static_cast<unsigned long>(surface->width),
                       static_cast<unsigned long>(surface->height), 1},
             surface->texture, 0UL, 0UL, MetalOrigin{0, 0, 0});
  send<void>(encoder, "endEncoding");
  send<void>(command_buffer, "commit");
  send<void>(command_buffer, "waitUntilCompleted");
  const unsigned long status = send<unsigned long>(command_buffer, "status");
  send<void>(scratch, "release");
  return status == kMetalCommandBufferStatusCompleted ? kCeyxDisplayOk
                                                      : kCeyxDisplayGpuSubmissionFailed;
}

}  // namespace ceyx::display

#endif  // defined(__APPLE__)
