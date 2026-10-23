#ifndef FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_C_API_H_
#define FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_C_API_H_

#include <flutter_plugin_registrar.h>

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

#if defined(__cplusplus)
}  // extern "C"
#endif

#endif  // FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_C_API_H_
