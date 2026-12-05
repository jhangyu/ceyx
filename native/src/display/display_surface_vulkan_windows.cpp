// display_surface_vulkan_windows.cpp — Windows memory adapter of the Vulkan
// display backend.
//
// The Windows engine composites through ANGLE on D3D11 and opens external
// textures from a DXGI shared handle (external_texture_d3d.cc,
// EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE). The surface is therefore a D3D11
// texture with a shared NT handle, created on the adapter whose LUID equals
// the Vulkan device's, and imported into Vulkan as
// VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT (VK_KHR_external_memory_win32).

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include "display_surface_vulkan.h"

#include <cstring>
#include <mutex>
#include <new>

namespace ceyx::display::vulkan {
namespace {

// One D3D11 device for the process, on the Vulkan device's adapter.
std::mutex g_d3d_lock;
ID3D11Device *g_d3d_device = nullptr;
uint8_t g_d3d_luid[VK_LUID_SIZE] = {};

ID3D11Device *d3d_device_for(const Device &device) {
  if (!device.identity.deviceLUIDValid) return nullptr;
  std::lock_guard<std::mutex> guard(g_d3d_lock);
  if (g_d3d_device != nullptr &&
      std::memcmp(g_d3d_luid, device.identity.deviceLUID, VK_LUID_SIZE) == 0) {
    return g_d3d_device;
  }
  IDXGIFactory1 *factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) {
    return nullptr;
  }
  ID3D11Device *created = nullptr;
  IDXGIAdapter1 *adapter = nullptr;
  for (UINT index = 0; created == nullptr &&
                       factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND;
       ++index) {
    DXGI_ADAPTER_DESC1 description{};
    if (SUCCEEDED(adapter->GetDesc1(&description)) &&
        std::memcmp(&description.AdapterLuid, device.identity.deviceLUID, VK_LUID_SIZE) == 0) {
      const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2,
                        D3D11_SDK_VERSION, &created, nullptr, nullptr);
    }
    adapter->Release();
  }
  factory->Release();
  if (created == nullptr) return nullptr;
  if (g_d3d_device != nullptr) g_d3d_device->Release();
  g_d3d_device = created;
  std::memcpy(g_d3d_luid, device.identity.deviceLUID, VK_LUID_SIZE);
  return g_d3d_device;
}

}  // namespace

PFN_vkGetInstanceProcAddr load_loader_entry_point() {
  HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
  if (loader == nullptr) return nullptr;
  // Through the generic function-pointer type: FARPROC's signature is unrelated.
  return reinterpret_cast<PFN_vkGetInstanceProcAddr>(
      reinterpret_cast<void (*)()>(GetProcAddress(loader, "vkGetInstanceProcAddr")));
}

uint32_t engine_queue_family() { return VK_QUEUE_FAMILY_EXTERNAL; }

// ANGLE opens the share handle only when the texture format equals its EGL
// config's render-target format (Renderer11::validateShareHandle); the
// engine's RGBA8888 config resolves to ANGLE's first config, GL_BGRA8_EXT.
int32_t surface_pixel_format() { return kCeyxDisplayPixelFormatBgra8; }

int32_t create_external_image(const Device &device, int32_t width, int32_t height,
                              ExternalImage *out) {
  auto get_handle_properties = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
      device.device_function("vkGetMemoryWin32HandlePropertiesKHR"));
  if (get_handle_properties == nullptr) return kCeyxDisplayMissingGpuCapability;
  ID3D11Device *d3d_device = d3d_device_for(device);
  if (d3d_device == nullptr) return kCeyxDisplayNoGpuDevice;

  D3D11_TEXTURE2D_DESC description{};
  description.Width = static_cast<UINT>(width);
  description.Height = static_cast<UINT>(height);
  description.MipLevels = 1;
  description.ArraySize = 1;
  description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  description.SampleDesc.Count = 1;
  description.Usage = D3D11_USAGE_DEFAULT;
  description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  description.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  ID3D11Texture2D *texture = nullptr;
  if (FAILED(d3d_device->CreateTexture2D(&description, nullptr, &texture))) {
    return kCeyxDisplayAllocationFailed;
  }
  IDXGIResource1 *resource = nullptr;
  HANDLE shared_handle = nullptr;
  const bool shared =
      SUCCEEDED(texture->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void **>(&resource))) &&
      SUCCEEDED(resource->CreateSharedHandle(
          nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared_handle));
  if (resource != nullptr) resource->Release();
  if (!shared) {
    texture->Release();
    return kCeyxDisplayAllocationFailed;
  }

  const DeviceFunctions &functions = *device.functions;
  VkImage image = VK_NULL_HANDLE;
  VkMemoryWin32HandlePropertiesKHR handle_properties{};
  handle_properties.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
  int32_t type = -1;
  VkMemoryRequirements requirements{};
  if (create_surface_image(device, width, height, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
                           &image) == VK_SUCCESS &&
      get_handle_properties(device.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
                            shared_handle, &handle_properties) == VK_SUCCESS) {
    functions.get_image_memory_requirements(device.device, image, &requirements);
    type = find_memory_type(device, requirements.memoryTypeBits & handle_properties.memoryTypeBits, 0);
  }
  // Import does not take ownership of the NT handle; the surface keeps it
  // for the engine and closes it in destroy_external_image.
  VkMemoryDedicatedAllocateInfo dedicated_info{};
  dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  dedicated_info.image = image;
  VkImportMemoryWin32HandleInfoKHR import_info{};
  import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
  import_info.pNext = &dedicated_info;
  import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
  import_info.handle = shared_handle;
  VkMemoryAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocate_info.pNext = &import_info;
  allocate_info.allocationSize = requirements.size;
  allocate_info.memoryTypeIndex = static_cast<uint32_t>(type);
  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (type < 0 ||
      functions.allocate_memory(device.device, &allocate_info, nullptr, &memory) != VK_SUCCESS ||
      functions.bind_image_memory(device.device, image, memory, 0) != VK_SUCCESS) {
    if (memory != VK_NULL_HANDLE) functions.free_memory(device.device, memory, nullptr);
    if (image != VK_NULL_HANDLE) functions.destroy_image(device.device, image, nullptr);
    CloseHandle(shared_handle);
    texture->Release();
    return kCeyxDisplayAllocationFailed;
  }
  out->image = image;
  out->memory = memory;
  out->allocation_size = requirements.size;
  out->engine_handle = reinterpret_cast<uint64_t>(shared_handle);
  out->platform_object = texture;
  return kCeyxDisplayOk;
}

int32_t attach_platform_buffer(const Device &, int32_t, int32_t, void *, ExternalImage *) {
  return kCeyxDisplayInvalidArgument;
}

void destroy_external_image(const Device &device, ExternalImage *image) {
  if (image->image != VK_NULL_HANDLE) device.functions->destroy_image(device.device, image->image, nullptr);
  if (image->memory != VK_NULL_HANDLE) device.functions->free_memory(device.device, image->memory, nullptr);
  if (image->engine_handle != 0) CloseHandle(reinterpret_cast<HANDLE>(image->engine_handle));
  if (image->platform_object != nullptr) {
    auto *texture = static_cast<ID3D11Texture2D *>(image->platform_object);
    ID3D11Device *texture_device = nullptr;
    texture->GetDevice(&texture_device);
    texture->Release();
    // D3D11 defers destruction until Flush: https://learn.microsoft.com/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-flush
    if (texture_device != nullptr) {
      ID3D11DeviceContext *context = nullptr;
      texture_device->GetImmediateContext(&context);
      context->ClearState();
      context->Flush();
      context->Release();
      texture_device->Release();
    }
  }
  *image = ExternalImage{};
}

int32_t external_engine_handle(const Device &, const ExternalImage &image,
                               CeyxDisplayEngineHandle *handle_out) {
  handle_out->handle = image.engine_handle;
  return kCeyxDisplayOk;
}

}  // namespace ceyx::display::vulkan

#endif  // defined(_WIN32)
