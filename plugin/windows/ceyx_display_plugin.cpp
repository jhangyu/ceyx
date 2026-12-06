// Windows half of the display-surface texture bridge: hands the surface's
// shared D3D11 NT handle to the engine as a DXGI shared-handle GPU surface
// texture (external_texture_d3d.cc opens it through ANGLE).

#include "include/ceyx/ceyx_display_plugin_c_api.h"

#include <flutter/encodable_value.h>
#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <flutter/standard_method_codec.h>
#include <flutter/texture_registrar.h>
#include <windows.h>
#include <dxgi.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace {

// C ABI of native/src/display/ceyx_display_surface.h.
struct CeyxDisplayEngineHandle {
  uint64_t handle;
  uint64_t allocation_size;
  int32_t width;
  int32_t height;
  int32_t pixel_format;
  uint32_t generation;
  uint8_t device_uuid[16];
  uint8_t driver_uuid[16];
};
using EngineHandleFunction = int32_t (*)(void *, CeyxDisplayEngineHandle *);

// Looked up in the decoder library Dart has already loaded; the plugin has
// no link-time dependency on it (Libraries/ ships only the DLL). A found
// function is cached. A failed lookup is not cached, so a later call retries
// once Dart has loaded the library, and it is logged once.
EngineHandleFunction engine_handle_function() {
  static std::mutex lock;
  static EngineHandleFunction cached = nullptr;
  static bool failure_logged = false;
  std::lock_guard<std::mutex> guard(lock);
  if (cached != nullptr) return cached;
  HMODULE library = GetModuleHandleW(L"dng_decoder_native.dll");
  if (library == nullptr) {
    if (!failure_logged) {
      failure_logged = true;
      char message[256];
      snprintf(message, sizeof(message),
               "ceyx display: expected the loaded library dng_decoder_native.dll, "
               "GetModuleHandleW failed with error %lu\n", GetLastError());
      OutputDebugStringA(message);
      fputs(message, stderr);
    }
    return nullptr;
  }
  cached = reinterpret_cast<EngineHandleFunction>(
      GetProcAddress(library, "ceyx_display_surface_engine_handle"));
  if (cached == nullptr && !failure_logged) {
    failure_logged = true;
    char message[256];
    snprintf(message, sizeof(message),
             "ceyx display: dng_decoder_native.dll has no symbol "
             "ceyx_display_surface_engine_handle, GetProcAddress failed with error %lu\n",
             GetLastError());
    OutputDebugStringA(message);
    fputs(message, stderr);
  }
  return cached;
}

// LUID of the adapter the engine renders with (ANGLE's D3D11 device), read
// once at plugin registration. The decoder library reads it through
// CeyxDisplayEngineAdapterLuid when it selects its Vulkan device, so the
// shared texture lives on the adapter the engine opens it on.
std::mutex g_engine_adapter_lock;
bool g_engine_adapter_known = false;
LUID g_engine_adapter_luid{};

void record_engine_adapter(flutter::PluginRegistrarWindows *registrar) {
  // The registrar reads the engine's ANGLE device adapter directly
  // (FlutterDesktopPluginRegistrarGetGraphicsAdapter, Flutter 3.50.1).
  IDXGIAdapter *adapter = nullptr;
  registrar->GetGraphicsAdapter(&adapter);
  DXGI_ADAPTER_DESC description{};
  const bool read = adapter != nullptr && SUCCEEDED(adapter->GetDesc(&description));
  if (adapter != nullptr) adapter->Release();
  if (!read) {
    char message[256];
    snprintf(message, sizeof(message),
             "ceyx display: expected the engine's DXGI adapter from the plugin registrar, "
             "got adapter=%p; the decoder cannot match the engine's GPU\n",
             static_cast<void *>(adapter));
    OutputDebugStringA(message);
    fputs(message, stderr);
    return;
  }
  std::lock_guard<std::mutex> guard(g_engine_adapter_lock);
  g_engine_adapter_luid = description.AdapterLuid;
  g_engine_adapter_known = true;
}

class DisplayTexture {
 public:
  explicit DisplayTexture(void *surface)
      : surface_(surface),
        variant_(flutter::GpuSurfaceTexture(
            kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle,
            [this](size_t, size_t) { return Descriptor(); })) {}

  // Platform thread: re-reads the shared handle (it changes only when a
  // resize replaces the backing image). The descriptor covers the whole
  // backing image; Dart crops it to the frame (CeyxDisplaySurfaceView), the
  // same on every platform.
  bool Refresh() {
    const EngineHandleFunction function = engine_handle_function();
    CeyxDisplayEngineHandle handle{};
    if (function == nullptr || function(surface_, &handle) != 0 || handle.handle == 0) return false;
    FlutterDesktopGpuSurfaceDescriptor descriptor{};
    descriptor.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
    descriptor.handle = reinterpret_cast<void *>(handle.handle);
    descriptor.width = descriptor.visible_width = static_cast<size_t>(handle.width);
    descriptor.height = descriptor.visible_height = static_cast<size_t>(handle.height);
    descriptor.format = kFlutterDesktopPixelFormatBGRA8888;
    std::lock_guard<std::mutex> guard(lock_);
    latest_ = descriptor;
    return true;
  }

  flutter::TextureVariant *variant() { return &variant_; }

 private:
  // Raster thread: serves a copy only that thread touches.
  const FlutterDesktopGpuSurfaceDescriptor *Descriptor() {
    std::lock_guard<std::mutex> guard(lock_);
    served_ = latest_;
    return served_.handle == nullptr ? nullptr : &served_;
  }

  void *surface_;
  std::mutex lock_;
  FlutterDesktopGpuSurfaceDescriptor latest_{};
  FlutterDesktopGpuSurfaceDescriptor served_{};
  flutter::TextureVariant variant_;
};

class CeyxDisplayPlugin : public flutter::Plugin {
 public:
  explicit CeyxDisplayPlugin(flutter::TextureRegistrar *textures) : textures_(textures) {}

  void HandleMethodCall(const flutter::MethodCall<flutter::EncodableValue> &call,
                        std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
    const auto *arguments = std::get_if<flutter::EncodableMap>(call.arguments());
    const auto argument = [arguments](const char *name) -> int64_t {
      if (arguments == nullptr) return 0;
      const auto found = arguments->find(flutter::EncodableValue(name));
      return found == arguments->end() ? 0 : found->second.LongValue();
    };
    if (call.method_name() == "register") {
      auto texture = std::make_unique<DisplayTexture>(reinterpret_cast<void *>(argument("surface")));
      if (!texture->Refresh()) {
        result->Error("surface_unavailable", "The display surface has no engine handle.");
        return;
      }
      const int64_t texture_id = textures_->RegisterTexture(texture->variant());
      registered_[texture_id] = std::move(texture);
      result->Success(flutter::EncodableValue(texture_id));
      return;
    }
    const int64_t texture_id = argument("textureId");
    const auto found = registered_.find(texture_id);
    if (found == registered_.end()) {
      result->Error("unknown_texture", "No display surface is registered under this id.");
      return;
    }
    if (call.method_name() == "frameAvailable" || call.method_name() == "refresh") {
      if (!found->second->Refresh()) {
        result->Error("surface_unavailable", "The display surface has no engine handle.");
        return;
      }
      textures_->MarkTextureFrameAvailable(texture_id);
      result->Success();
    } else if (call.method_name() == "unregister") {
      // The engine drops the texture on its raster thread; the reply waits
      // for that, so Dart may release the native surface afterwards.
      std::shared_ptr<DisplayTexture> texture = std::move(found->second);
      registered_.erase(found);
      std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>> shared_result =
          std::move(result);
      textures_->UnregisterTexture(texture_id, [texture, shared_result]() {
        shared_result->Success();
      });
    } else {
      result->NotImplemented();
    }
  }

 private:
  flutter::TextureRegistrar *textures_;
  std::map<int64_t, std::unique_ptr<DisplayTexture>> registered_;
};

}  // namespace

void CeyxDisplayPluginCApiRegisterWithRegistrar(FlutterDesktopPluginRegistrarRef registrar_reference) {
  flutter::PluginRegistrarWindows *registrar =
      flutter::PluginRegistrarManager::GetInstance()->GetRegistrar<flutter::PluginRegistrarWindows>(
          registrar_reference);
  auto channel = std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
      registrar->messenger(), "ceyx/display_surface",
      &flutter::StandardMethodCodec::GetInstance());
  record_engine_adapter(registrar);
  auto plugin = std::make_unique<CeyxDisplayPlugin>(registrar->texture_registrar());
  channel->SetMethodCallHandler([plugin_pointer = plugin.get()](const auto &call, auto result) {
    plugin_pointer->HandleMethodCall(call, std::move(result));
  });
  // The handler stays registered with the messenger after `channel` goes out
  // of scope (same pattern as Flutter's plugin template).
  registrar->AddPlugin(std::move(plugin));
}

bool CeyxDisplayEngineAdapterLuid(uint8_t luid_out[8]) {
  std::lock_guard<std::mutex> guard(g_engine_adapter_lock);
  if (!g_engine_adapter_known) return false;
  static_assert(sizeof(g_engine_adapter_luid) == 8, "LUID size");
  std::memcpy(luid_out, &g_engine_adapter_luid, sizeof(g_engine_adapter_luid));
  return true;
}
