// display_surface_vulkan_android.cpp — Android memory adapter of the Vulkan
// display backend, plus the JNI bridge the plugin calls.
//
// Flutter's Android texture API takes android.media.Image objects
// (ImageTextureEntry.pushImage), and the only public way to obtain an Image
// over a GPU buffer is an ImageWriter/ImageReader pair. The plugin therefore
// dequeues an Image from its ImageWriter and hands the Image's HardwareBuffer
// to native, which imports the AHardwareBuffer into Vulkan
// (VK_ANDROID_external_memory_android_hardware_buffer). Writes then land in
// the very buffer the engine samples after the plugin queues and pushes it.

#if defined(__ANDROID__)

#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <dlfcn.h>
#include <jni.h>

#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR
#endif
#include "display_surface_vulkan.h"

#include "ceyx_display_surface.h"
#include "display_surface_backend.h"

namespace ceyx::display::vulkan {

PFN_vkGetInstanceProcAddr load_loader_entry_point() {
  void *loader = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
  if (loader == nullptr) return nullptr;
  return reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(loader, "vkGetInstanceProcAddr"));
}

// The AHardwareBuffer extension requires VK_EXT_queue_family_foreign; the
// engine and the buffer queue are foreign to this Vulkan instance.
uint32_t engine_queue_family() { return VK_QUEUE_FAMILY_FOREIGN_EXT; }

int32_t surface_pixel_format() { return kCeyxDisplayPixelFormatRgba8; }

int32_t create_external_image(const Device &device, int32_t, int32_t, ExternalImage *out) {
  if (device.device_function("vkGetAndroidHardwareBufferPropertiesANDROID") == nullptr) {
    return kCeyxDisplayMissingGpuCapability;
  }
  *out = ExternalImage{};
  return kCeyxDisplayOk;
}

int32_t attach_platform_buffer(const Device &device, int32_t width, int32_t height,
                               void *platform_buffer, ExternalImage *out) {
  auto get_properties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
      device.device_function("vkGetAndroidHardwareBufferPropertiesANDROID"));
  if (get_properties == nullptr) return kCeyxDisplayMissingGpuCapability;
  auto *buffer = static_cast<AHardwareBuffer *>(platform_buffer);
  AHardwareBuffer_Desc description{};
  AHardwareBuffer_describe(buffer, &description);
  if (description.width != static_cast<uint32_t>(width) ||
      description.height != static_cast<uint32_t>(height) ||
      description.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM) {
    return kCeyxDisplayInvalidArgument;
  }
  VkAndroidHardwareBufferFormatPropertiesANDROID format_properties{};
  format_properties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
  VkAndroidHardwareBufferPropertiesANDROID properties{};
  properties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
  properties.pNext = &format_properties;
  if (get_properties(device.device, buffer, &properties) != VK_SUCCESS) {
    return kCeyxDisplayInvalidArgument;
  }
  const DeviceFunctions &functions = *device.functions;
  VkImage image = VK_NULL_HANDLE;
  if (create_surface_image(device, width, height,
                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
                           &image) != VK_SUCCESS) {
    return kCeyxDisplayAllocationFailed;
  }
  const int32_t type = find_memory_type(device, properties.memoryTypeBits, 0);
  VkMemoryDedicatedAllocateInfo dedicated_info{};
  dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  dedicated_info.image = image;
  VkImportAndroidHardwareBufferInfoANDROID import_info{};
  import_info.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
  import_info.pNext = &dedicated_info;
  import_info.buffer = buffer;
  VkMemoryAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocate_info.pNext = &import_info;
  allocate_info.allocationSize = properties.allocationSize;
  allocate_info.memoryTypeIndex = static_cast<uint32_t>(type);
  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (type < 0 ||
      functions.allocate_memory(device.device, &allocate_info, nullptr, &memory) != VK_SUCCESS ||
      functions.bind_image_memory(device.device, image, memory, 0) != VK_SUCCESS) {
    if (memory != VK_NULL_HANDLE) functions.free_memory(device.device, memory, nullptr);
    functions.destroy_image(device.device, image, nullptr);
    return kCeyxDisplayAllocationFailed;
  }
  // The Vulkan import holds its own reference; this one keeps the buffer
  // alive for the engine handle until the surface lets go of it.
  AHardwareBuffer_acquire(buffer);
  out->image = image;
  out->memory = memory;
  out->allocation_size = properties.allocationSize;
  out->engine_handle = reinterpret_cast<uint64_t>(buffer);
  out->platform_object = buffer;
  return kCeyxDisplayOk;
}

void destroy_external_image(const Device &device, ExternalImage *image) {
  if (image->image != VK_NULL_HANDLE) device.functions->destroy_image(device.device, image->image, nullptr);
  if (image->memory != VK_NULL_HANDLE) device.functions->free_memory(device.device, image->memory, nullptr);
  if (image->platform_object != nullptr) {
    AHardwareBuffer_release(static_cast<AHardwareBuffer *>(image->platform_object));
  }
  *image = ExternalImage{};
}

int32_t external_engine_handle(const Device &, const ExternalImage &image,
                               CeyxDisplayEngineHandle *handle_out) {
  handle_out->handle = image.engine_handle;
  return kCeyxDisplayOk;
}

}  // namespace ceyx::display::vulkan

// JNI bridge for plugin/android (com.example.ceyx.CeyxDisplayPlugin).
extern "C" {

JNIEXPORT jint JNICALL Java_com_example_ceyx_CeyxDisplayPlugin_nativeAttachHardwareBuffer(
    JNIEnv *environment, jclass, jlong surface, jobject hardware_buffer) {
  AHardwareBuffer *buffer = AHardwareBuffer_fromHardwareBuffer(environment, hardware_buffer);
  if (buffer == nullptr) return kCeyxDisplayInvalidArgument;
  return ceyx::display::attach_platform_buffer(reinterpret_cast<void *>(surface), buffer);
}

// Surface size packed as (width << 32) | height, or 0 for an invalid surface.
JNIEXPORT jlong JNICALL Java_com_example_ceyx_CeyxDisplayPlugin_nativeSurfaceSize(JNIEnv *, jclass,
                                                                                  jlong surface) {
  CeyxDisplayEngineHandle handle{};
  ceyx_display_surface_engine_handle(reinterpret_cast<void *>(surface), &handle);
  return (static_cast<jlong>(handle.width) << 32) | static_cast<jlong>(handle.height);
}

}  // extern "C"

#endif  // defined(__ANDROID__)
