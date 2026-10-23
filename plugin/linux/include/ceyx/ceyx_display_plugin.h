#ifndef FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_H_
#define FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_H_

#include <flutter_linux/flutter_linux.h>

G_BEGIN_DECLS

#ifdef FLUTTER_PLUGIN_IMPL
#define FLUTTER_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define FLUTTER_PLUGIN_EXPORT
#endif

// Registers native display surfaces (native/src/display) as Flutter external
// textures. Channel "ceyx/display_surface"; see plugin/lib/src/display_surface.dart.
FLUTTER_PLUGIN_EXPORT void ceyx_display_plugin_register_with_registrar(
    FlPluginRegistrar* registrar);

G_END_DECLS

#endif  // FLUTTER_PLUGIN_CEYX_DISPLAY_PLUGIN_H_
