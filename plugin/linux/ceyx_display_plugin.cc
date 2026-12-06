// Linux half of the display-surface texture bridge. The Linux embedder
// composites with OpenGL only, so the surface's Vulkan memory (exported by
// native as an opaque file descriptor) is imported into the engine's GL
// context with GL_EXT_memory_object_fd inside FlTextureGL::populate, where
// that context is current. Unregistering deletes the GL objects at once in a
// plugin-owned EGL context shared with the engine's.

#include "include/ceyx/ceyx_display_plugin.h"

#include <dlfcn.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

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
using EngineHandleFunction = int32_t (*)(void*, CeyxDisplayEngineHandle*);

// Looked up in the decoder library Dart has already loaded (matched by its
// SONAME); the plugin has no link-time dependency on it. A found function is
// cached. A failed lookup is not cached, so a later call retries once Dart has
// loaded the library, and it is logged once.
GMutex g_engine_handle_lock;
EngineHandleFunction g_engine_handle_function = nullptr;
bool g_engine_handle_failure_logged = false;

EngineHandleFunction engine_handle_function() {
  g_mutex_lock(&g_engine_handle_lock);
  if (g_engine_handle_function == nullptr) {
    void* library = dlopen("libdng_decoder_native.so", RTLD_NOW | RTLD_NOLOAD);
    if (library == nullptr) {
      if (!g_engine_handle_failure_logged) {
        g_engine_handle_failure_logged = true;
        g_warning("ceyx display: expected the loaded library libdng_decoder_native.so, "
                  "dlopen(RTLD_NOLOAD) failed: %s", dlerror());
      }
    } else {
      g_engine_handle_function = reinterpret_cast<EngineHandleFunction>(
          dlsym(library, "ceyx_display_surface_engine_handle"));
      if (g_engine_handle_function == nullptr && !g_engine_handle_failure_logged) {
        g_engine_handle_failure_logged = true;
        g_warning("ceyx display: libdng_decoder_native.so has no symbol "
                  "ceyx_display_surface_engine_handle: %s", dlerror());
      }
      dlclose(library);  // drops only the reference RTLD_NOLOAD added
    }
  }
  EngineHandleFunction function = g_engine_handle_function;
  g_mutex_unlock(&g_engine_handle_lock);
  return function;
}

// Unregistered textures delete their GL objects at once. The engine's GL
// context is current only inside populate, and the embedder gives plugins no
// way to make it current elsewhere. So populate records the engine's EGL
// display and context, and the plugin owns one more EGL context in the same
// share group (EGL 1.5 spec 3.7.3: textures and, per EXT_external_objects,
// memory objects are shared objects) that is made current to delete.
GMutex g_cleanup_lock;
EGLDisplay g_engine_display = EGL_NO_DISPLAY;
EGLContext g_engine_context = EGL_NO_CONTEXT;
EGLContext g_cleanup_context = EGL_NO_CONTEXT;

// Raster thread, engine context current.
void record_engine_context() {
  g_mutex_lock(&g_cleanup_lock);
  if (g_engine_context == EGL_NO_CONTEXT) {
    g_engine_display = eglGetCurrentDisplay();
    g_engine_context = eglGetCurrentContext();
  }
  g_mutex_unlock(&g_cleanup_lock);
}

// Caller holds g_cleanup_lock and has a recorded engine context.
bool ensure_cleanup_context() {
  if (g_cleanup_context != EGL_NO_CONTEXT) return true;
  EGLint config_identifier = 0;
  EGLConfig config = nullptr;
  EGLint config_count = 0;
  const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  if (eglQueryContext(g_engine_display, g_engine_context, EGL_CONFIG_ID, &config_identifier) ==
      EGL_TRUE) {
    const EGLint config_attributes[] = {EGL_CONFIG_ID, config_identifier, EGL_NONE};
    eglChooseConfig(g_engine_display, config_attributes, &config, 1, &config_count);
  }
  if (config_count == 1) {
    g_cleanup_context =
        eglCreateContext(g_engine_display, config, g_engine_context, context_attributes);
  }
  if (g_cleanup_context == EGL_NO_CONTEXT) {
    g_warning("ceyx display: creating the plugin EGL context shared with the engine failed, "
              "EGL error 0x%x", eglGetError());
    return false;
  }
  return true;
}

void delete_gl_objects_in_current_context(GLuint texture_name, GLuint memory_object) {
  if (texture_name != 0) glDeleteTextures(1, &texture_name);
  if (memory_object != 0) glDeleteMemoryObjectsEXT(1, &memory_object);
}

// Platform thread: deletes through the plugin context, then restores the
// thread's previous EGL binding.
void delete_gl_objects_at_unregister(GLuint texture_name, GLuint memory_object) {
  if (texture_name == 0 && memory_object == 0) return;
  g_mutex_lock(&g_cleanup_lock);
  if (g_engine_context == EGL_NO_CONTEXT) {
    g_mutex_unlock(&g_cleanup_lock);
    g_warning("ceyx display: GL texture %u and memory object %u were not deleted, "
              "the engine's EGL context was never recorded", texture_name, memory_object);
    return;
  }
  if (ensure_cleanup_context()) {
    const EGLContext previous_context = eglGetCurrentContext();
    const EGLDisplay previous_display = eglGetCurrentDisplay();
    const EGLSurface previous_draw = eglGetCurrentSurface(EGL_DRAW);
    const EGLSurface previous_read = eglGetCurrentSurface(EGL_READ);
    if (eglMakeCurrent(g_engine_display, EGL_NO_SURFACE, EGL_NO_SURFACE, g_cleanup_context) ==
        EGL_TRUE) {
      delete_gl_objects_in_current_context(texture_name, memory_object);
      glFlush();
      if (previous_context == EGL_NO_CONTEXT) {
        eglMakeCurrent(g_engine_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      } else {
        eglMakeCurrent(previous_display, previous_draw, previous_read, previous_context);
      }
    } else {
      g_warning("ceyx display: GL texture %u and memory object %u were not deleted, "
                "making the plugin EGL context current failed, EGL error 0x%x",
                texture_name, memory_object, eglGetError());
    }
  }
  g_mutex_unlock(&g_cleanup_lock);
}

}  // namespace

G_DECLARE_FINAL_TYPE(CeyxDisplayTexture, ceyx_display_texture, CEYX, DISPLAY_TEXTURE, FlTextureGL)

struct _CeyxDisplayTexture {
  FlTextureGL parent_instance;
  void* surface;
  // Written on the platform thread by refresh, consumed by populate.
  GMutex lock;
  int pending_descriptor;
  CeyxDisplayEngineHandle pending;
  uint32_t known_generation;
  gboolean has_known_generation;
  // Raster thread only.
  GLuint memory_object;
  GLuint texture_name;
  int32_t width;
  int32_t height;
};

G_DEFINE_TYPE(CeyxDisplayTexture, ceyx_display_texture, fl_texture_gl_get_type())

// Raster thread, engine context current.
static void delete_gl_objects(CeyxDisplayTexture* self) {
  delete_gl_objects_in_current_context(self->texture_name, self->memory_object);
  self->texture_name = 0;
  self->memory_object = 0;
}

static gboolean ceyx_display_texture_populate(FlTextureGL* texture, uint32_t* target,
                                              uint32_t* name, uint32_t* width,
                                              uint32_t* height, GError** error) {
  CeyxDisplayTexture* self = CEYX_DISPLAY_TEXTURE(texture);
  record_engine_context();
  g_mutex_lock(&self->lock);
  const int descriptor = self->pending_descriptor;
  const CeyxDisplayEngineHandle handle = self->pending;
  self->pending_descriptor = -1;
  g_mutex_unlock(&self->lock);

  if (descriptor >= 0) {
    if (!epoxy_has_gl_extension("GL_EXT_memory_object_fd")) {
      close(descriptor);
      g_set_error(error, g_quark_from_static_string("ceyx_display"), 1,
                  "GL_EXT_memory_object_fd is not available in the engine's GL context");
      return FALSE;
    }
    GLubyte device_uuid[GL_UUID_SIZE_EXT] = {};
    glGetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, device_uuid);
    if (std::memcmp(device_uuid, handle.device_uuid, GL_UUID_SIZE_EXT) != 0) {
      close(descriptor);
      g_set_error(error, g_quark_from_static_string("ceyx_display"), 2,
                  "The engine's GL device is not the GPU that owns the display surface");
      return FALSE;
    }
    delete_gl_objects(self);
    glCreateMemoryObjectsEXT(1, &self->memory_object);
    // Native allocates the image memory as a dedicated allocation.
    const GLint dedicated = GL_TRUE;
    glMemoryObjectParameterivEXT(self->memory_object, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
    // Ownership of the descriptor passes to GL on import.
    glImportMemoryFdEXT(self->memory_object, handle.allocation_size, GL_HANDLE_TYPE_OPAQUE_FD_EXT,
                        descriptor);
    glGenTextures(1, &self->texture_name);
    glBindTexture(GL_TEXTURE_2D, self->texture_name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, GL_RGBA8, handle.width, handle.height,
                         self->memory_object, 0);
    self->width = handle.width;
    self->height = handle.height;
    if (glGetError() != GL_NO_ERROR) {
      delete_gl_objects(self);
      g_set_error(error, g_quark_from_static_string("ceyx_display"), 3,
                  "Importing the display surface memory into GL failed");
      return FALSE;
    }
  }
  if (self->texture_name == 0) {
    g_set_error(error, g_quark_from_static_string("ceyx_display"), 4,
                "The display surface has not been imported yet");
    return FALSE;
  }
  *target = GL_TEXTURE_2D;
  *name = self->texture_name;
  *width = static_cast<uint32_t>(self->width);
  *height = static_cast<uint32_t>(self->height);
  return TRUE;
}

static void ceyx_display_texture_dispose(GObject* object) {
  CeyxDisplayTexture* self = CEYX_DISPLAY_TEXTURE(object);
  if (self->pending_descriptor >= 0) close(self->pending_descriptor);
  self->pending_descriptor = -1;
  delete_gl_objects_at_unregister(self->texture_name, self->memory_object);
  self->texture_name = 0;
  self->memory_object = 0;
  G_OBJECT_CLASS(ceyx_display_texture_parent_class)->dispose(object);
}

static void ceyx_display_texture_finalize(GObject* object) {
  g_mutex_clear(&CEYX_DISPLAY_TEXTURE(object)->lock);
  G_OBJECT_CLASS(ceyx_display_texture_parent_class)->finalize(object);
}

static void ceyx_display_texture_class_init(CeyxDisplayTextureClass* klass) {
  FL_TEXTURE_GL_CLASS(klass)->populate = ceyx_display_texture_populate;
  G_OBJECT_CLASS(klass)->dispose = ceyx_display_texture_dispose;
  G_OBJECT_CLASS(klass)->finalize = ceyx_display_texture_finalize;
}

static void ceyx_display_texture_init(CeyxDisplayTexture* self) {
  g_mutex_init(&self->lock);
  self->pending_descriptor = -1;
}

// Platform thread: exports a descriptor for new backing memory. The native
// side hands out a fresh descriptor on every call, so an unchanged
// generation closes it again.
static gboolean ceyx_display_texture_refresh(CeyxDisplayTexture* self) {
  const EngineHandleFunction function = engine_handle_function();
  CeyxDisplayEngineHandle handle{};
  if (function == nullptr || function(self->surface, &handle) != 0) return FALSE;
  const int descriptor = static_cast<int>(handle.handle);
  g_mutex_lock(&self->lock);
  if (self->has_known_generation && handle.generation == self->known_generation) {
    g_mutex_unlock(&self->lock);
    close(descriptor);
    return TRUE;
  }
  if (self->pending_descriptor >= 0) close(self->pending_descriptor);
  self->pending_descriptor = descriptor;
  self->pending = handle;
  self->known_generation = handle.generation;
  self->has_known_generation = TRUE;
  g_mutex_unlock(&self->lock);
  return TRUE;
}

// ---- plugin ----

G_DECLARE_FINAL_TYPE(CeyxDisplayPlugin, ceyx_display_plugin, CEYX, DISPLAY_PLUGIN, GObject)

struct _CeyxDisplayPlugin {
  GObject parent_instance;
  FlTextureRegistrar* textures;
  GHashTable* registered;  // texture id -> CeyxDisplayTexture (owned)
};

G_DEFINE_TYPE(CeyxDisplayPlugin, ceyx_display_plugin, g_object_get_type())

static int64_t argument(FlValue* arguments, const char* name) {
  if (arguments == nullptr || fl_value_get_type(arguments) != FL_VALUE_TYPE_MAP) return 0;
  FlValue* value = fl_value_lookup_string(arguments, name);
  return value != nullptr && fl_value_get_type(value) == FL_VALUE_TYPE_INT ? fl_value_get_int(value)
                                                                         : 0;
}

static FlMethodResponse* error_response(const char* code, const char* message) {
  return FL_METHOD_RESPONSE(fl_method_error_response_new(code, message, nullptr));
}

static FlMethodResponse* handle_method_call(CeyxDisplayPlugin* self, FlMethodCall* call) {
  const gchar* method = fl_method_call_get_name(call);
  FlValue* arguments = fl_method_call_get_args(call);
  if (strcmp(method, "register") == 0) {
    CeyxDisplayTexture* texture =
        CEYX_DISPLAY_TEXTURE(g_object_new(ceyx_display_texture_get_type(), nullptr));
    texture->surface = reinterpret_cast<void*>(argument(arguments, "surface"));
    if (!ceyx_display_texture_refresh(texture) ||
        !fl_texture_registrar_register_texture(self->textures, FL_TEXTURE(texture))) {
      g_object_unref(texture);
      return error_response("surface_unavailable", "The display surface has no engine handle.");
    }
    const int64_t texture_id = fl_texture_get_id(FL_TEXTURE(texture));
    g_hash_table_insert(self->registered, GINT_TO_POINTER(texture_id), texture);
    g_autoptr(FlValue) result = fl_value_new_int(texture_id);
    return FL_METHOD_RESPONSE(fl_method_success_response_new(result));
  }
  const int64_t texture_id = argument(arguments, "textureId");
  auto* texture = static_cast<CeyxDisplayTexture*>(
      g_hash_table_lookup(self->registered, GINT_TO_POINTER(texture_id)));
  if (texture == nullptr) {
    return error_response("unknown_texture", "No display surface is registered under this id.");
  }
  if (strcmp(method, "frameAvailable") == 0 || strcmp(method, "refresh") == 0) {
    if (!ceyx_display_texture_refresh(texture)) {
      return error_response("surface_unavailable", "The display surface has no engine handle.");
    }
    fl_texture_registrar_mark_texture_frame_available(self->textures, FL_TEXTURE(texture));
    return FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
  }
  if (strcmp(method, "unregister") == 0) {
    fl_texture_registrar_unregister_texture(self->textures, FL_TEXTURE(texture));
    g_hash_table_remove(self->registered, GINT_TO_POINTER(texture_id));
    return FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
  }
  return FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
}

static void ceyx_display_plugin_dispose(GObject* object) {
  CeyxDisplayPlugin* self = CEYX_DISPLAY_PLUGIN(object);
  g_clear_pointer(&self->registered, g_hash_table_unref);
  g_clear_object(&self->textures);
  G_OBJECT_CLASS(ceyx_display_plugin_parent_class)->dispose(object);
}

static void ceyx_display_plugin_class_init(CeyxDisplayPluginClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = ceyx_display_plugin_dispose;
}

static void ceyx_display_plugin_init(CeyxDisplayPlugin* self) {
  self->registered = g_hash_table_new_full(g_direct_hash, g_direct_equal, nullptr, g_object_unref);
}

static void method_call_callback(FlMethodChannel*, FlMethodCall* call, gpointer user_data) {
  g_autoptr(FlMethodResponse) response = handle_method_call(CEYX_DISPLAY_PLUGIN(user_data), call);
  fl_method_call_respond(call, response, nullptr);
}

void ceyx_display_plugin_register_with_registrar(FlPluginRegistrar* registrar) {
  CeyxDisplayPlugin* plugin =
      CEYX_DISPLAY_PLUGIN(g_object_new(ceyx_display_plugin_get_type(), nullptr));
  plugin->textures =
      FL_TEXTURE_REGISTRAR(g_object_ref(fl_plugin_registrar_get_texture_registrar(registrar)));
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  g_autoptr(FlMethodChannel) channel =
      fl_method_channel_new(fl_plugin_registrar_get_messenger(registrar), "ceyx/display_surface",
                            FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(channel, method_call_callback, g_object_ref(plugin),
                                            g_object_unref);
  g_object_unref(plugin);
}
