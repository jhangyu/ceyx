// display_surface_vulkan.cpp — Vulkan backend of the display surface
// (Windows, Linux, Android): image layout and queue-family ownership, GPU
// copies, and the device lease shared with Halide. Memory comes from the
// operating-system adapter (display_surface_vulkan_<os>.cpp).

#if !defined(__APPLE__)

#include "display_surface_vulkan.h"

#include <cstring>
#include <new>

#include "display_surface_backend.h"

struct halide_vulkan_memory_allocator;
// Halide v21 Vulkan runtime (HalideRuntimeVulkan.h). Declared here instead of
// including that header because it defines its own Vulkan handle types.
extern "C" int halide_vulkan_acquire_context(void *user_context,
                                             halide_vulkan_memory_allocator **allocator,
                                             VkInstance *instance, VkDevice *device,
                                             VkPhysicalDevice *physical_device, VkQueue *queue,
                                             uint32_t *queue_family_index,
                                             VkDebugUtilsMessengerEXT *messenger, bool create);
extern "C" int halide_vulkan_release_context(void *user_context, VkInstance instance,
                                             VkDevice device, VkQueue queue,
                                             VkDebugUtilsMessengerEXT messenger);

namespace ceyx::display {
namespace vulkan {
namespace {

constexpr VkImageUsageFlags kSurfaceImageUsage =
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

// Loaded for the device Halide currently holds. Only touched while a lease is
// held, and Halide's context lock serializes leases.
DeviceFunctions g_functions;
VkDevice g_functions_device = VK_NULL_HANDLE;
VkPhysicalDeviceIDProperties g_identity{};
VkPhysicalDeviceMemoryProperties g_memory_properties{};

template <typename Function>
bool load(PFN_vkGetDeviceProcAddr get, VkDevice device, const char *name, Function *out) {
  *out = reinterpret_cast<Function>(get(device, name));
  return *out != nullptr;
}

bool load_device_functions(const Device &device) {
  DeviceFunctions functions;
  functions.get_device_proc_address = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      device.get_instance_proc_address(device.instance, "vkGetDeviceProcAddr"));
  const PFN_vkGetDeviceProcAddr get = functions.get_device_proc_address;
  if (get == nullptr) return false;
  const VkDevice handle = device.device;
  const bool loaded =
      load(get, handle, "vkCreateImage", &functions.create_image) &&
      load(get, handle, "vkDestroyImage", &functions.destroy_image) &&
      load(get, handle, "vkGetImageMemoryRequirements", &functions.get_image_memory_requirements) &&
      load(get, handle, "vkBindImageMemory", &functions.bind_image_memory) &&
      load(get, handle, "vkCreateBuffer", &functions.create_buffer) &&
      load(get, handle, "vkDestroyBuffer", &functions.destroy_buffer) &&
      load(get, handle, "vkGetBufferMemoryRequirements", &functions.get_buffer_memory_requirements) &&
      load(get, handle, "vkBindBufferMemory", &functions.bind_buffer_memory) &&
      load(get, handle, "vkAllocateMemory", &functions.allocate_memory) &&
      load(get, handle, "vkFreeMemory", &functions.free_memory) &&
      load(get, handle, "vkMapMemory", &functions.map_memory) &&
      load(get, handle, "vkCreateCommandPool", &functions.create_command_pool) &&
      load(get, handle, "vkDestroyCommandPool", &functions.destroy_command_pool) &&
      load(get, handle, "vkAllocateCommandBuffers", &functions.allocate_command_buffers) &&
      load(get, handle, "vkBeginCommandBuffer", &functions.begin_command_buffer) &&
      load(get, handle, "vkEndCommandBuffer", &functions.end_command_buffer) &&
      load(get, handle, "vkCmdPipelineBarrier", &functions.command_pipeline_barrier) &&
      load(get, handle, "vkCmdCopyBuffer", &functions.command_copy_buffer) &&
      load(get, handle, "vkCmdCopyBufferToImage", &functions.command_copy_buffer_to_image) &&
      load(get, handle, "vkCreateFence", &functions.create_fence) &&
      load(get, handle, "vkDestroyFence", &functions.destroy_fence) &&
      load(get, handle, "vkQueueSubmit", &functions.queue_submit) &&
      load(get, handle, "vkWaitForFences", &functions.wait_for_fences);
  if (!loaded) return false;

  // Core since Vulkan 1.1; Halide creates a Vulkan 1.3 instance.
  auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      device.get_instance_proc_address(device.instance, "vkGetPhysicalDeviceProperties2"));
  auto get_memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
      device.get_instance_proc_address(device.instance, "vkGetPhysicalDeviceMemoryProperties"));
  if (get_properties == nullptr || get_memory_properties == nullptr) return false;
  VkPhysicalDeviceIDProperties identity{};
  identity.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  VkPhysicalDeviceProperties2 properties{};
  properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  properties.pNext = &identity;
  get_properties(device.physical_device, &properties);
  identity.pNext = nullptr;
  get_memory_properties(device.physical_device, &g_memory_properties);
  g_identity = identity;
  g_functions = functions;
  g_functions_device = handle;
  return true;
}

// Holds Halide's Vulkan context (and with it the queue) for one operation.
class DeviceLease {
 public:
  DeviceLease() {
    static const PFN_vkGetInstanceProcAddr loader = load_loader_entry_point();
    if (loader == nullptr) {
      status_ = kCeyxDisplayNoGpuDevice;
      return;
    }
    halide_vulkan_memory_allocator *allocator = nullptr;
    if (halide_vulkan_acquire_context(nullptr, &allocator, &device_.instance, &device_.device,
                                      &device_.physical_device, &device_.queue,
                                      &device_.queue_family_index, &messenger_, true) != 0) {
      status_ = kCeyxDisplayNoGpuDevice;
      return;
    }
    acquired_ = true;
    device_.get_instance_proc_address = loader;
    if (g_functions_device != device_.device && !load_device_functions(device_)) {
      status_ = kCeyxDisplayMissingGpuCapability;
      return;
    }
    device_.functions = &g_functions;
    device_.identity = g_identity;
    device_.memory_properties = g_memory_properties;
    status_ = kCeyxDisplayOk;
  }
  ~DeviceLease() {
    if (acquired_) {
      halide_vulkan_release_context(nullptr, device_.instance, device_.device, device_.queue,
                                    messenger_);
    }
  }
  DeviceLease(const DeviceLease &) = delete;
  DeviceLease &operator=(const DeviceLease &) = delete;

  int32_t status() const { return status_; }
  const Device &device() const { return device_; }

 private:
  Device device_;
  VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
  bool acquired_ = false;
  int32_t status_ = kCeyxDisplayNoGpuDevice;
};

// Records commands into a one-time command buffer, submits it on the leased
// queue and waits for completion.
template <typename Record>
int32_t submit_and_wait(const Device &device, Record &&record) {
  const DeviceFunctions &functions = *device.functions;
  VkCommandPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
  pool_info.queueFamilyIndex = device.queue_family_index;
  VkCommandPool pool = VK_NULL_HANDLE;
  // ponytail: one pool per operation; keep one per thread if per-frame cost shows up.
  if (functions.create_command_pool(device.device, &pool_info, nullptr, &pool) != VK_SUCCESS) {
    return kCeyxDisplayGpuSubmissionFailed;
  }
  int32_t result = kCeyxDisplayGpuSubmissionFailed;
  VkFence fence = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  allocate_info.commandPool = pool;
  allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  allocate_info.commandBufferCount = 1;
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VkFenceCreateInfo fence_info{};
  fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (functions.allocate_command_buffers(device.device, &allocate_info, &command_buffer) ==
          VK_SUCCESS &&
      functions.begin_command_buffer(command_buffer, &begin_info) == VK_SUCCESS) {
    record(command_buffer);
    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &command_buffer;
    if (functions.end_command_buffer(command_buffer) == VK_SUCCESS &&
        functions.create_fence(device.device, &fence_info, nullptr, &fence) == VK_SUCCESS &&
        functions.queue_submit(device.queue, 1, &submit_info, fence) == VK_SUCCESS &&
        functions.wait_for_fences(device.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS) {
      result = kCeyxDisplayOk;
    }
  }
  if (fence != VK_NULL_HANDLE) functions.destroy_fence(device.device, fence, nullptr);
  functions.destroy_command_pool(device.device, pool, nullptr);
  return result;
}

VkImageMemoryBarrier image_barrier(VkImage image) {
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return barrier;
}

}  // namespace

int32_t find_memory_type(const Device &device, uint32_t type_bits,
                         VkMemoryPropertyFlags required) {
  for (uint32_t index = 0; index < device.memory_properties.memoryTypeCount; ++index) {
    if ((type_bits & (1u << index)) != 0 &&
        (device.memory_properties.memoryTypes[index].propertyFlags & required) == required) {
      return static_cast<int32_t>(index);
    }
  }
  return -1;
}

VkResult create_surface_image(const Device &device, int32_t width, int32_t height,
                              VkExternalMemoryHandleTypeFlagBits handle_type,
                              VkImage *image_out) {
  VkExternalMemoryImageCreateInfo external_info{};
  external_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
  external_info.handleTypes = handle_type;
  VkImageCreateInfo image_info{};
  image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_info.pNext = &external_info;
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
  image_info.extent = {static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = kSurfaceImageUsage;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  return device.functions->create_image(device.device, &image_info, nullptr, image_out);
}

}  // namespace vulkan

using vulkan::Device;
using vulkan::DeviceLease;

struct BackendSurface {
  int32_t width = 0;
  int32_t height = 0;
  vulkan::ExternalImage image;
  // Layout bookkeeping: the image starts UNDEFINED, is TRANSFER_DST_OPTIMAL
  // and owned by the decode queue family while acquired, and GENERAL and
  // owned by the engine's queue family after present.
  bool has_contents = false;
  bool acquired = false;
};

namespace {

// Moves the image to the decode queue in TRANSFER_DST_OPTIMAL. Caller holds a lease.
int32_t acquire_locked(const Device &device, BackendSurface *surface) {
  if (surface->image.image == VK_NULL_HANDLE) return kCeyxDisplayNotBound;
  if (surface->acquired) return kCeyxDisplayOk;
  const int32_t result = vulkan::submit_and_wait(device, [&](VkCommandBuffer command_buffer) {
    VkImageMemoryBarrier barrier = vulkan::image_barrier(surface->image.image);
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (surface->has_contents) {
      // Queue-family ownership acquire from the display engine.
      barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.srcQueueFamilyIndex = vulkan::engine_queue_family();
      barrier.dstQueueFamilyIndex = device.queue_family_index;
    } else {
      barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    device.functions->command_pipeline_barrier(
        command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
        nullptr, 0, nullptr, 1, &barrier);
  });
  if (result == kCeyxDisplayOk) surface->acquired = true;
  return result;
}

int32_t create_scratch_buffer(const Device &device, uint64_t bytes, VkBuffer *buffer_out,
                              VkDeviceMemory *memory_out, uint8_t **mapped_out) {
  const vulkan::DeviceFunctions &functions = *device.functions;
  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size = bytes;
  buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (functions.create_buffer(device.device, &buffer_info, nullptr, buffer_out) != VK_SUCCESS) {
    return kCeyxDisplayAllocationFailed;
  }
  VkMemoryRequirements requirements{};
  functions.get_buffer_memory_requirements(device.device, *buffer_out, &requirements);
  const int32_t type = vulkan::find_memory_type(
      device, requirements.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkMemoryAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocate_info.allocationSize = requirements.size;
  allocate_info.memoryTypeIndex = static_cast<uint32_t>(type);
  void *mapped = nullptr;
  if (type < 0 ||
      functions.allocate_memory(device.device, &allocate_info, nullptr, memory_out) != VK_SUCCESS) {
    functions.destroy_buffer(device.device, *buffer_out, nullptr);
    return kCeyxDisplayAllocationFailed;
  }
  if (functions.bind_buffer_memory(device.device, *buffer_out, *memory_out, 0) != VK_SUCCESS ||
      functions.map_memory(device.device, *memory_out, 0, VK_WHOLE_SIZE, 0, &mapped) !=
          VK_SUCCESS) {
    functions.destroy_buffer(device.device, *buffer_out, nullptr);
    functions.free_memory(device.device, *memory_out, nullptr);
    return kCeyxDisplayAllocationFailed;
  }
  *mapped_out = static_cast<uint8_t *>(mapped);
  return kCeyxDisplayOk;
}

}  // namespace

int32_t backend_create(int32_t width, int32_t height, BackendSurface **out) {
  DeviceLease lease;
  if (lease.status() != kCeyxDisplayOk) return lease.status();
  auto *surface = new (std::nothrow) BackendSurface();
  if (surface == nullptr) return kCeyxDisplayAllocationFailed;
  surface->width = width;
  surface->height = height;
  const int32_t result = vulkan::create_external_image(lease.device(), width, height, &surface->image);
  if (result != kCeyxDisplayOk) {
    delete surface;
    return result;
  }
  *out = surface;
  return kCeyxDisplayOk;
}

int32_t backend_attach_platform_buffer(BackendSurface *surface, void *platform_buffer) {
  DeviceLease lease;
  if (lease.status() != kCeyxDisplayOk) return lease.status();
  vulkan::ExternalImage attached;
  const int32_t result = vulkan::attach_platform_buffer(lease.device(), surface->width,
                                                        surface->height, platform_buffer, &attached);
  if (result != kCeyxDisplayOk) return result;
  vulkan::destroy_external_image(lease.device(), &surface->image);
  surface->image = attached;
  surface->has_contents = false;
  surface->acquired = false;
  return kCeyxDisplayOk;
}

void backend_destroy(BackendSurface *surface) {
  if (surface == nullptr) return;
  DeviceLease lease;
  if (lease.status() == kCeyxDisplayOk) {
    vulkan::destroy_external_image(lease.device(), &surface->image);
  }
  delete surface;
}

int32_t backend_pixel_format(const BackendSurface *) { return kCeyxDisplayPixelFormatRgba8; }

int32_t backend_acquire_for_write(BackendSurface *surface, CeyxDisplayWriteTarget *target_out) {
  DeviceLease lease;
  if (lease.status() != kCeyxDisplayOk) return lease.status();
  const int32_t result = acquire_locked(lease.device(), surface);
  if (result != kCeyxDisplayOk) return result;
  target_out->gpu_image = reinterpret_cast<uint64_t>(surface->image.image);
  target_out->width = surface->width;
  target_out->height = surface->height;
  target_out->pixel_format = kCeyxDisplayPixelFormatRgba8;
  return kCeyxDisplayOk;
}

int32_t backend_present(BackendSurface *surface) {
  if (surface->image.image == VK_NULL_HANDLE) return kCeyxDisplayNotBound;
  if (!surface->acquired) return kCeyxDisplayOk;
  DeviceLease lease;
  if (lease.status() != kCeyxDisplayOk) return lease.status();
  const Device &device = lease.device();
  const int32_t result = vulkan::submit_and_wait(device, [&](VkCommandBuffer command_buffer) {
    // Queue-family ownership release to the display engine.
    VkImageMemoryBarrier barrier = vulkan::image_barrier(surface->image.image);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = device.queue_family_index;
    barrier.dstQueueFamilyIndex = vulkan::engine_queue_family();
    device.functions->command_pipeline_barrier(
        command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
        nullptr, 0, nullptr, 1, &barrier);
  });
  if (result == kCeyxDisplayOk) {
    surface->acquired = false;
    surface->has_contents = true;
  }
  return result;
}

int32_t backend_engine_handle(BackendSurface *surface, CeyxDisplayEngineHandle *handle_out) {
  DeviceLease lease;
  if (lease.status() != kCeyxDisplayOk) return lease.status();
  if (surface->image.image == VK_NULL_HANDLE) return kCeyxDisplayNotBound;
  handle_out->allocation_size = surface->image.allocation_size;
  handle_out->pixel_format = kCeyxDisplayPixelFormatRgba8;
  std::memcpy(handle_out->device_uuid, lease.device().identity.deviceUUID, VK_UUID_SIZE);
  std::memcpy(handle_out->driver_uuid, lease.device().identity.driverUUID, VK_UUID_SIZE);
  return vulkan::external_engine_handle(lease.device(), surface->image, handle_out);
}

int32_t backend_run_copy_program(BackendSurface *surface, const CopyProgram &program) {
  DeviceLease lease;
  if (lease.status() != kCeyxDisplayOk) return lease.status();
  const Device &device = lease.device();
  int32_t result = acquire_locked(device, surface);
  if (result != kCeyxDisplayOk) return result;

  VkBuffer scratch = VK_NULL_HANDLE;
  VkDeviceMemory scratch_memory = VK_NULL_HANDLE;
  uint8_t *mapped = nullptr;
  result = create_scratch_buffer(device, program.scratch_bytes, &scratch, &scratch_memory, &mapped);
  if (result != kCeyxDisplayOk) return result;
  for (const SeedWord &seed : program.seeds) {
    std::memcpy(mapped + seed.offset, &seed.value, sizeof(seed.value));
  }
  // Host writes before vkQueueSubmit are visible to the device (coherent memory).
  result = vulkan::submit_and_wait(device, [&](VkCommandBuffer command_buffer) {
    const vulkan::DeviceFunctions &functions = *device.functions;
    VkMemoryBarrier step_barrier{};
    step_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    step_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    step_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    std::vector<VkBufferCopy> copies;
    for (const auto &step : program.steps) {
      copies.clear();
      for (const CopyRegion &region : step) {
        copies.push_back({region.source_offset, region.destination_offset, region.size});
      }
      functions.command_copy_buffer(command_buffer, scratch, scratch,
                                    static_cast<uint32_t>(copies.size()), copies.data());
      functions.command_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &step_barrier, 0,
                                         nullptr, 0, nullptr);
    }
    VkBufferImageCopy image_copy{};
    image_copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    image_copy.imageExtent = {static_cast<uint32_t>(surface->width),
                              static_cast<uint32_t>(surface->height), 1};
    functions.command_copy_buffer_to_image(command_buffer, scratch, surface->image.image,
                                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &image_copy);
  });
  device.functions->destroy_buffer(device.device, scratch, nullptr);
  device.functions->free_memory(device.device, scratch_memory, nullptr);
  return result;
}

}  // namespace ceyx::display

#endif  // !defined(__APPLE__)
