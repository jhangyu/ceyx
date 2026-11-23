// display_surface_vulkan_linux.cpp — Linux memory adapter of the Vulkan
// display backend.
//
// The Linux embedder renders with OpenGL only (fl_engine.cc), so the image is
// allocated in Vulkan with exportable memory and exported as an opaque file
// descriptor (VK_KHR_external_memory_fd); the plugin imports that descriptor
// into the engine's GL context with GL_EXT_memory_object_fd, which defines
// only the opaque handle type.

#if defined(__linux__) && !defined(__ANDROID__)

#include <dlfcn.h>

#include "display_surface_vulkan.h"

namespace ceyx::display::vulkan {

PFN_vkGetInstanceProcAddr load_loader_entry_point() {
  // Same loader Halide's runtime opens (libvulkan.so.1); the production
  // library never links it.
  void *loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (loader == nullptr) return nullptr;
  return reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(loader, "vkGetInstanceProcAddr"));
}

uint32_t engine_queue_family() { return VK_QUEUE_FAMILY_EXTERNAL; }

int32_t surface_pixel_format() { return kCeyxDisplayPixelFormatRgba8; }

int32_t create_external_image(const Device &device, int32_t width, int32_t height,
                              ExternalImage *out) {
  if (device.device_function("vkGetMemoryFdKHR") == nullptr) {
    return kCeyxDisplayMissingGpuCapability;
  }
  const DeviceFunctions &functions = *device.functions;
  VkImage image = VK_NULL_HANDLE;
  if (create_surface_image(device, width, height, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                           &image) != VK_SUCCESS) {
    return kCeyxDisplayAllocationFailed;
  }
  VkMemoryRequirements requirements{};
  functions.get_image_memory_requirements(device.device, image, &requirements);
  const int32_t type = find_memory_type(device, requirements.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  // Dedicated allocation: GL marks the imported object dedicated to match.
  VkMemoryDedicatedAllocateInfo dedicated_info{};
  dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  dedicated_info.image = image;
  VkExportMemoryAllocateInfo export_info{};
  export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
  export_info.pNext = &dedicated_info;
  export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  VkMemoryAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocate_info.pNext = &export_info;
  allocate_info.allocationSize = requirements.size;
  allocate_info.memoryTypeIndex = static_cast<uint32_t>(type);
  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (type < 0 ||
      functions.allocate_memory(device.device, &allocate_info, nullptr, &memory) != VK_SUCCESS) {
    functions.destroy_image(device.device, image, nullptr);
    return kCeyxDisplayAllocationFailed;
  }
  if (functions.bind_image_memory(device.device, image, memory, 0) != VK_SUCCESS) {
    functions.destroy_image(device.device, image, nullptr);
    functions.free_memory(device.device, memory, nullptr);
    return kCeyxDisplayAllocationFailed;
  }
  out->image = image;
  out->memory = memory;
  out->allocation_size = requirements.size;
  return kCeyxDisplayOk;
}

int32_t attach_platform_buffer(const Device &, int32_t, int32_t, void *, ExternalImage *) {
  return kCeyxDisplayInvalidArgument;
}

void destroy_external_image(const Device &device, ExternalImage *image) {
  if (image->image != VK_NULL_HANDLE) device.functions->destroy_image(device.device, image->image, nullptr);
  if (image->memory != VK_NULL_HANDLE) device.functions->free_memory(device.device, image->memory, nullptr);
  *image = ExternalImage{};
}

int32_t external_engine_handle(const Device &device, const ExternalImage &image,
                               CeyxDisplayEngineHandle *handle_out) {
  auto get_memory_fd =
      reinterpret_cast<PFN_vkGetMemoryFdKHR>(device.device_function("vkGetMemoryFdKHR"));
  if (get_memory_fd == nullptr) return kCeyxDisplayMissingGpuCapability;
  VkMemoryGetFdInfoKHR fd_info{};
  fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
  fd_info.memory = image.memory;
  fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  int descriptor = -1;
  if (get_memory_fd(device.device, &fd_info, &descriptor) != VK_SUCCESS || descriptor < 0) {
    return kCeyxDisplayAllocationFailed;
  }
  handle_out->handle = static_cast<uint64_t>(descriptor);
  return kCeyxDisplayOk;
}

}  // namespace ceyx::display::vulkan

#endif  // defined(__linux__) && !defined(__ANDROID__)
