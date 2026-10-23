/// Native-owned GPU display surfaces shown through Flutter's [Texture].
///
/// A surface is one shareable GPU image on the ceyx decode device
/// (native/src/display). Pixels are written by GPU commands and sampled by the
/// engine in place — no pixel ever passes through the Dart heap. The platform
/// plugin (channel `ceyx/display_surface`) registers the surface with the
/// engine's texture registrar; the same sequence runs on every platform:
///
/// ```dart
/// final surface = await CeyxDisplaySurface.create(width, height);
/// surface.fillTestPattern();      // or a decode delivering into it
/// await surface.present();
/// ... CeyxDisplaySurfaceView(surface: surface) ...
/// await surface.dispose();
/// ```
///
/// After [present] the image belongs to the display engine; the next write
/// must rewrite the whole frame (its prior contents are undefined).
library;

import 'dart:ffi' as ffi;

import 'package:ffi/ffi.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';

import 'dng_bindings.dart';

typedef _CreateNative =
    ffi.Int32 Function(ffi.Int32, ffi.Int32, ffi.Pointer<ffi.Pointer<ffi.Void>>);
typedef _CreateDart = int Function(int, int, ffi.Pointer<ffi.Pointer<ffi.Void>>);
typedef _ResizeNative = ffi.Int32 Function(ffi.Pointer<ffi.Void>, ffi.Int32, ffi.Int32);
typedef _ResizeDart = int Function(ffi.Pointer<ffi.Void>, int, int);
typedef _SurfaceNative = ffi.Int32 Function(ffi.Pointer<ffi.Void>);
typedef _SurfaceDart = int Function(ffi.Pointer<ffi.Void>);
typedef _ReleaseNative = ffi.Void Function(ffi.Pointer<ffi.Void>);
typedef _ReleaseDart = void Function(ffi.Pointer<ffi.Void>);

/// Bindings to the display-surface entry points of `dng_decoder_native`.
class CeyxDisplaySurfaceBindings {
  /// Loads from the SAME library [DngNativeBindings] resolves.
  CeyxDisplaySurfaceBindings.fromLibrary(ffi.DynamicLibrary lib)
    : create = lib.lookupFunction<_CreateNative, _CreateDart>(
        'ceyx_display_surface_create',
      ),
      resize = lib.lookupFunction<_ResizeNative, _ResizeDart>(
        'ceyx_display_surface_resize',
      ),
      present = lib.lookupFunction<_SurfaceNative, _SurfaceDart>(
        'ceyx_display_surface_present',
      ),
      fillTestPattern = lib.lookupFunction<_SurfaceNative, _SurfaceDart>(
        'ceyx_display_surface_fill_test_pattern',
      ),
      release = lib.lookupFunction<_ReleaseNative, _ReleaseDart>(
        'ceyx_display_surface_release',
      );

  final _CreateDart create;
  final _ResizeDart resize;
  final _SurfaceDart present;
  final _SurfaceDart fillTestPattern;
  final _ReleaseDart release;
}

/// A native display-surface call failed. [code] is the native result code.
class CeyxDisplaySurfaceException implements Exception {
  CeyxDisplaySurfaceException(this.operation, this.code);

  final String operation;
  final int code;

  static const Map<int, String> _names = {
    -1: 'invalid argument',
    -2: 'no GPU device',
    -3: 'missing GPU capability',
    -4: 'allocation failed',
    -5: 'GPU submission failed',
    -6: 'surface not bound to a texture',
  };

  @override
  String toString() =>
      'CeyxDisplaySurfaceException: $operation failed with $code '
      '(${_names[code] ?? 'unknown'})';
}

/// One native GPU display surface registered as a Flutter texture.
class CeyxDisplaySurface {
  CeyxDisplaySurface._(this._handle, this.textureId, this._width, this._height);

  static const MethodChannel _channel = MethodChannel('ceyx/display_surface');
  static CeyxDisplaySurfaceBindings? _bindingsInstance;
  static CeyxDisplaySurfaceBindings get _bindings => _bindingsInstance ??=
      CeyxDisplaySurfaceBindings.fromLibrary(DngNativeBindings.load().library);

  final ffi.Pointer<ffi.Void> _handle;

  /// The engine texture id; pass it to [Texture] (or use [CeyxDisplaySurfaceView]).
  final int textureId;
  int _width;
  int _height;
  bool _disposed = false;

  int get width => _width;
  int get height => _height;

  /// Address of the native surface, for native producers that write into it.
  int get address => _handle.address;

  /// Allocates a [width] x [height] surface and registers it as a texture.
  static Future<CeyxDisplaySurface> create(int width, int height) async {
    final out = calloc<ffi.Pointer<ffi.Void>>();
    final ffi.Pointer<ffi.Void> handle;
    try {
      _check('create', _bindings.create(width, height, out));
      handle = out.value;
    } finally {
      calloc.free(out);
    }
    try {
      final textureId = await _channel.invokeMethod<int>('register', {
        'surface': handle.address,
      });
      return CeyxDisplaySurface._(handle, textureId!, width, height);
    } catch (_) {
      _bindings.release(handle);
      rethrow;
    }
  }

  /// Writes eight horizontal colour bands through a GPU device buffer (red,
  /// green, blue, white, black, cyan, magenta, yellow from the top), the same
  /// one-copy write a decode uses. Call [present] after.
  void fillTestPattern() {
    _checkAlive();
    _check('fillTestPattern', _bindings.fillTestPattern(_handle));
  }

  /// Waits for the GPU writes and shows the frame.
  Future<void> present() async {
    _checkAlive();
    _check('present', _bindings.present(_handle));
    await _channel.invokeMethod<void>('frameAvailable', {'textureId': textureId});
  }

  /// Replaces the backing image with one of the new size; contents are
  /// undefined until the next write and [present].
  Future<void> resize(int width, int height) async {
    _checkAlive();
    _check('resize', _bindings.resize(_handle, width, height));
    _width = width;
    _height = height;
    await _channel.invokeMethod<void>('refresh', {'textureId': textureId});
  }

  /// Unregisters the texture, then frees the native surface.
  Future<void> dispose() async {
    if (_disposed) return;
    _disposed = true;
    await _channel.invokeMethod<void>('unregister', {'textureId': textureId});
    _bindings.release(_handle);
  }

  void _checkAlive() {
    if (_disposed) throw StateError('CeyxDisplaySurface used after dispose');
  }

  static void _check(String operation, int code) {
    if (code != 0) throw CeyxDisplaySurfaceException(operation, code);
  }
}

/// Shows a [CeyxDisplaySurface] at its aspect ratio, scaled by [fit].
class CeyxDisplaySurfaceView extends StatelessWidget {
  const CeyxDisplaySurfaceView({
    super.key,
    required this.surface,
    this.fit = BoxFit.contain,
    this.filterQuality = FilterQuality.low,
  });

  final CeyxDisplaySurface surface;
  final BoxFit fit;
  final FilterQuality filterQuality;

  @override
  Widget build(BuildContext context) {
    return FittedBox(
      fit: fit,
      child: SizedBox(
        width: surface.width.toDouble(),
        height: surface.height.toDouble(),
        child: Texture(textureId: surface.textureId, filterQuality: filterQuality),
      ),
    );
  }
}
