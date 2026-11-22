#import "CeyxDisplayPlugin.h"

#import <CoreVideo/CoreVideo.h>
#import <dlfcn.h>

// C ABI of native/src/display/ceyx_display_surface.h.
typedef struct {
  uint64_t handle;
  uint64_t allocation_size;
  int32_t width;
  int32_t height;
  int32_t pixel_format;
  uint32_t generation;
  uint8_t device_uuid[16];
  uint8_t driver_uuid[16];
} CeyxDisplayEngineHandle;
typedef int32_t (*CeyxEngineHandleFunction)(void *, CeyxDisplayEngineHandle *);

// Looked up in the decoder library Dart has already loaded (matched by its
// install name, as the Linux and Windows plugins do); the plugin has no
// link-time dependency on it. A found function is cached. A failed lookup is
// not cached, so a later call retries once Dart has loaded the library, and
// it is logged once.
static CeyxEngineHandleFunction CeyxEngineHandleLookup(void) {
  static CeyxEngineHandleFunction cached = NULL;
  static BOOL failureLogged = NO;
  @synchronized([CeyxDisplayPlugin class]) {
    if (cached != NULL) return cached;
    void *library = dlopen("libdng_decoder_native.dylib", RTLD_NOW | RTLD_NOLOAD);
    if (library == NULL) {
      if (!failureLogged) {
        failureLogged = YES;
        NSLog(@"ceyx display: expected the loaded library libdng_decoder_native.dylib, dlopen(RTLD_NOLOAD) failed: %s",
              dlerror());
      }
      return NULL;
    }
    cached = (CeyxEngineHandleFunction)dlsym(library, "ceyx_display_surface_engine_handle");
    if (cached == NULL && !failureLogged) {
      failureLogged = YES;
      NSLog(@"ceyx display: libdng_decoder_native.dylib has no symbol ceyx_display_surface_engine_handle: %s",
            dlerror());
    }
    dlclose(library);  // drops only the reference RTLD_NOLOAD added
    return cached;
  }
}

// The engine pulls the IOSurface-backed CVPixelBuffer on its raster thread;
// the plugin reads it from native on the platform thread only.
@interface CeyxDisplayTexture : NSObject <FlutterTexture>
- (instancetype)initWithSurface:(void *)surface;
- (BOOL)refresh;
@end

@implementation CeyxDisplayTexture {
  void *_surface;
  CVPixelBufferRef _pixelBuffer;
}

- (instancetype)initWithSurface:(void *)surface {
  self = [super init];
  if (self) {
    _surface = surface;
  }
  return self;
}

- (BOOL)refresh {
  CeyxDisplayEngineHandle handle = {0};
  CeyxEngineHandleFunction engineHandle = CeyxEngineHandleLookup();
  if (engineHandle == NULL || engineHandle(_surface, &handle) != 0 || handle.handle == 0) {
    return NO;
  }
  CVPixelBufferRef buffer = CVPixelBufferRetain((CVPixelBufferRef)(uintptr_t)handle.handle);
  CVPixelBufferRef previous;
  @synchronized(self) {
    previous = _pixelBuffer;
    _pixelBuffer = buffer;
  }
  CVPixelBufferRelease(previous);
  return YES;
}

- (CVPixelBufferRef _Nullable)copyPixelBuffer {
  @synchronized(self) {
    return _pixelBuffer == NULL ? NULL : CVPixelBufferRetain(_pixelBuffer);
  }
}

- (void)dealloc {
  CVPixelBufferRelease(_pixelBuffer);
}

@end

@implementation CeyxDisplayPlugin {
  id<FlutterTextureRegistry> _textures;
  NSMutableDictionary<NSNumber *, CeyxDisplayTexture *> *_registered;
}

+ (void)registerWithRegistrar:(id<FlutterPluginRegistrar>)registrar {
  FlutterMethodChannel *channel =
      [FlutterMethodChannel methodChannelWithName:@"ceyx/display_surface"
                                  binaryMessenger:registrar.messenger];
  CeyxDisplayPlugin *instance = [[CeyxDisplayPlugin alloc] init];
  instance->_textures = registrar.textures;
  instance->_registered = [NSMutableDictionary dictionary];
  [registrar addMethodCallDelegate:instance channel:channel];
}

- (void)handleMethodCall:(FlutterMethodCall *)call result:(FlutterResult)result {
  NSDictionary *arguments = call.arguments;
  if ([call.method isEqualToString:@"register"]) {
    void *surface = (void *)(uintptr_t)[arguments[@"surface"] unsignedLongLongValue];
    CeyxDisplayTexture *texture = [[CeyxDisplayTexture alloc] initWithSurface:surface];
    if (![texture refresh]) {
      result([FlutterError errorWithCode:@"surface_unavailable"
                                 message:@"The display surface has no engine handle."
                                 details:nil]);
      return;
    }
    int64_t textureId = [_textures registerTexture:texture];
    _registered[@(textureId)] = texture;
    result(@(textureId));
    return;
  }
  NSNumber *textureId = arguments[@"textureId"];
  CeyxDisplayTexture *texture = textureId == nil ? nil : _registered[textureId];
  if (texture == nil) {
    result([FlutterError errorWithCode:@"unknown_texture"
                               message:@"No display surface is registered under this id."
                               details:nil]);
    return;
  }
  if ([call.method isEqualToString:@"frameAvailable"] || [call.method isEqualToString:@"refresh"]) {
    if (![texture refresh]) {
      result([FlutterError errorWithCode:@"surface_unavailable"
                                 message:@"The display surface has no engine handle."
                                 details:nil]);
      return;
    }
    [_textures textureFrameAvailable:textureId.longLongValue];
    result(nil);
  } else if ([call.method isEqualToString:@"unregister"]) {
    [_textures unregisterTexture:textureId.longLongValue];
    [_registered removeObjectForKey:textureId];
    result(nil);
  } else {
    result(FlutterMethodNotImplemented);
  }
}

@end
