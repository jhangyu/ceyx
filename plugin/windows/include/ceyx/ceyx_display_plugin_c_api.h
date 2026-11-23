#ifndef FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_C_API_H_
#define FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_C_API_H_

#include <flutter_plugin_registrar.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef FLUTTER_PLUGIN_IMPL
#define FLUTTER_PLUGIN_EXPORT __declspec(dllexport)
#else
#define FLUTTER_PLUGIN_EXPORT __declspec(dllimport)
#endif

#if defined(__cplusplus)
extern "C" {
#endif

// Registers native display surfaces (native/src/display) as Flutter external
// textures. Channel "ceyx/display_surface"; see plugin/lib/src/display_surface.dart.
FLUTTER_PLUGIN_EXPORT void CeyxDisplayPluginCApiRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar);

// Writes the 8-byte LUID of the DXGI adapter the engine renders with. False =
// not known (registration could not read it; the reason was logged). Looked
// up by name by the decoder library (vulkan_device_selection.cpp) when it
// selects its Vulkan device.
FLUTTER_PLUGIN_EXPORT bool CeyxDisplayEngineAdapterLuid(uint8_t luid_out[8]);

#if defined(__cplusplus)
}  // extern "C"
#endif

#endif  // FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_C_API_H_
