// display_surface_vulkan.h — shared types of the Vulkan display backend and
// the per-operating-system memory adapter it calls (Windows, Linux, Android).
//
// The common Vulkan code (display_surface_vulkan.cpp) runs on the device
// Halide decodes with, obtained through halide_vulkan_acquire_context, so a
// later Stage4 deliver copy stays on one device. Each operating system only
// decides where the image memory comes from and how the engine receives it.

#ifndef CEYX_DISPLAY_SURFACE_VULKAN_H
#define CEYX_DISPLAY_SURFACE_VULKAN_H

#if !defined(__APPLE__)

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <cstdint>

#include "ceyx_display_surface.h"

namespace ceyx::display::vulkan {

struct DeviceFunctions {
  PFN_vkGetDeviceProcAddr get_device_proc_address = nullptr;
  PFN_vkCreateImage create_image = nullptr;
  PFN_vkDestroyImage destroy_image = nullptr;
  PFN_vkGetImageMemoryRequirements get_image_memory_requirements = nullptr;
  PFN_vkBindImageMemory bind_image_memory = nullptr;
  PFN_vkCreateBuffer create_buffer = nullptr;
  PFN_vkDestroyBuffer destroy_buffer = nullptr;
  PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = nullptr;
  PFN_vkBindBufferMemory bind_buffer_memory = nullptr;
  PFN_vkAllocateMemory allocate_memory = nullptr;
  PFN_vkFreeMemory free_memory = nullptr;
  PFN_vkMapMemory map_memory = nullptr;
  PFN_vkCreateCommandPool create_command_pool = nullptr;
  PFN_vkDestroyCommandPool destroy_command_pool = nullptr;
  PFN_vkAllocateCommandBuffers allocate_command_buffers = nullptr;
  PFN_vkBeginCommandBuffer begin_command_buffer = nullptr;
  PFN_vkEndCommandBuffer end_command_buffer = nullptr;
  PFN_vkCmdPipelineBarrier command_pipeline_barrier = nullptr;
  PFN_vkCmdCopyBuffer command_copy_buffer = nullptr;
  PFN_vkCmdCopyBufferToImage command_copy_buffer_to_image = nullptr;
  PFN_vkCreateFence create_fence = nullptr;
  PFN_vkDestroyFence destroy_fence = nullptr;
  PFN_vkQueueSubmit queue_submit = nullptr;
  PFN_vkWaitForFences wait_for_fences = nullptr;
};

// The decode device, valid while a DeviceLease is alive.
struct Device {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queue_family_index = 0;
  const DeviceFunctions *functions = nullptr;
  PFN_vkGetInstanceProcAddr get_instance_proc_address = nullptr;
  VkPhysicalDeviceIDProperties identity{};
  VkPhysicalDeviceMemoryProperties memory_properties{};

  // Device-level entry point of an extension, or nullptr when the extension
  // is not enabled on the device.
  PFN_vkVoidFunction device_function(const char *name) const {
    return functions->get_device_proc_address(device, name);
  }
};

// The surface image and its memory, as produced by the operating-system adapter.
struct ExternalImage {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  uint64_t allocation_size = 0;
  uint64_t engine_handle = 0;     // what the engine receives (see the header)
  void *platform_object = nullptr;  // adapter-owned object (D3D texture, AHardwareBuffer)
};

// ---- implemented once per operating system ----

// The loader's vkGetInstanceProcAddr, or nullptr when no loader is installed.
PFN_vkGetInstanceProcAddr load_loader_entry_point();
// Queue family the display engine owns the image in after present.
uint32_t engine_queue_family();
// Allocates the shareable image. Android returns kCeyxDisplayOk with an empty
// image: its memory arrives through attach_platform_buffer.
int32_t create_external_image(const Device &device, int32_t width, int32_t height,
                              ExternalImage *out);
// Android only: imports a buffer handed over by the plugin. Other adapters
// answer kCeyxDisplayInvalidArgument.
int32_t attach_platform_buffer(const Device &device, int32_t width, int32_t height,
                               void *platform_buffer, ExternalImage *out);
void destroy_external_image(const Device &device, ExternalImage *image);
// Fills the adapter-specific part of the engine handle.
int32_t external_engine_handle(const Device &device, const ExternalImage &image,
                               CeyxDisplayEngineHandle *handle_out);

// ---- shared helpers for the adapters (display_surface_vulkan.cpp) ----

// Index of a memory type in `type_bits` with all `required` flags, or -1.
int32_t find_memory_type(const Device &device, uint32_t type_bits,
                         VkMemoryPropertyFlags required);
// Creates the 2D RGBA8 surface image with the given external handle type.
VkResult create_surface_image(const Device &device, int32_t width, int32_t height,
                              VkExternalMemoryHandleTypeFlagBits handle_type,
                              VkImage *image_out);

}  // namespace ceyx::display::vulkan

#endif  // !defined(__APPLE__)

#endif  // CEYX_DISPLAY_SURFACE_VULKAN_H
