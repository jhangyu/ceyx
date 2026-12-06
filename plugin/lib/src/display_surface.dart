/// Native-owned GPU display surfaces shown through Flutter's [Texture].
///
/// A surface is one shareable GPU image on the ceyx decode device
/// (native/src/display). Pixels are written by GPU commands and sampled by the
/// engine in place — no pixel ever passes through the Dart heap. The platform
/// plugin (channel `ceyx/display_surface`) registers the surface with the
/// engine's texture registrar; the same sequence runs on every platform:
///
/// ```dart
/// final surface = await CeyxDisplaySurface.create(1, 1);
/// await surface.decodeFile(path); // resizes to the image, decodes, presents
/// ... CeyxDisplaySurfaceView(surface: surface) ...
/// await surface.dispose();
/// ```
///
/// After [present] the image belongs to the display engine; the next write
/// must rewrite the whole frame (its prior contents are undefined).
///
/// A surface can be reused for successive images: [decodeFile] (through
/// [resize]) keeps the backing image, and so the engine handle, whenever the
/// new frame fits it; the frame is the top-left [width] x [height] of the
/// [textureWidth] x [textureHeight] image, and [CeyxDisplaySurfaceView] shows
/// only that part. The engine opens one GPU image per handle, so reusing a
/// surface costs no new engine allocation.
library;

import 'dart:ffi' as ffi;
import 'dart:io' show stderr;
import 'dart:isolate';
import 'dart:math' as math;

import 'package:ffi/ffi.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';

import 'decode_pool.dart' show CeyxDecodePool;
import 'dng_bindings.dart';
import 'dng_decoder_service.dart'
    show CeyxDecodeIntoError, DngDecodeException, DngErrorCode;
import 'gpu_shutdown.dart';

typedef _CreateNative =
    ffi.Int32 Function(ffi.Int32, ffi.Int32, ffi.Pointer<ffi.Pointer<ffi.Void>>);
typedef _CreateDart = int Function(int, int, ffi.Pointer<ffi.Pointer<ffi.Void>>);
typedef _ResizeNative = ffi.Int32 Function(ffi.Pointer<ffi.Void>, ffi.Int32, ffi.Int32);
typedef _ResizeDart = int Function(ffi.Pointer<ffi.Void>, int, int);
typedef _SurfaceNative = ffi.Int32 Function(ffi.Pointer<ffi.Void>);
typedef _SurfaceDart = int Function(ffi.Pointer<ffi.Void>);
typedef _ReleaseNative = ffi.Void Function(ffi.Pointer<ffi.Void>);
typedef _ReleaseDart = void Function(ffi.Pointer<ffi.Void>);
typedef _DecodeIntoSurfaceNative =
    ffi.Pointer<DngResult> Function(ffi.Pointer<Utf8>, ffi.Int32, ffi.Pointer<ffi.Void>);
typedef _DecodeIntoSurfaceDart =
    ffi.Pointer<DngResult> Function(ffi.Pointer<Utf8>, int, ffi.Pointer<ffi.Void>);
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
      ),
      decodeIntoSurface = lib.lookupFunction<_DecodeIntoSurfaceNative, _DecodeIntoSurfaceDart>(
        'ceyx_decode_into_display_surface',
      ),
      freeResult = lib.lookupFunction<DngFreeResultNative, DngFreeResultDart>(
        'dng_free_result',
      );

  final _CreateDart create;
  final _ResizeDart resize;
  final _SurfaceDart present;
  final _SurfaceDart fillTestPattern;
  final _ReleaseDart release;
  final _DecodeIntoSurfaceDart decodeIntoSurface;
  final DngFreeResultDart freeResult;
}

/// Runs on a background isolate: one native decode into the surface at
/// [surfaceAddress]. Returns (error code, width, height) of the native result.
(int, int, int) _decodeIntoSurfaceOnWorker(
  String filePath,
  int exifOrientation,
  int surfaceAddress,
) {
  final bindings = CeyxDisplaySurface._bindings;
  final path = filePath.toNativeUtf8();
  final result = bindings.decodeIntoSurface(
    path,
    exifOrientation,
    ffi.Pointer<ffi.Void>.fromAddress(surfaceAddress),
  );
  malloc.free(path);
  if (result == ffi.nullptr) {
    throw DngDecodeException(
      DngErrorCode.rgbaAllocFailed,
      'decode into display surface returned no result for $filePath',
    );
  }
  final outcome = (result.ref.errorCode, result.ref.width, result.ref.height);
  bindings.freeResult(result);
  return outcome;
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
  CeyxDisplaySurface._(this._handle, this.textureId, this._width, this._height)
    : _textureWidth = _width,
      _textureHeight = _height;

  static const MethodChannel _channel = MethodChannel('ceyx/display_surface');
  static CeyxDisplaySurfaceBindings? _bindingsInstance;
  static CeyxDisplaySurfaceBindings get _bindings => _bindingsInstance ??=
      CeyxDisplaySurfaceBindings.fromLibrary(DngNativeBindings.load().library);

  final ffi.Pointer<ffi.Void> _handle;

  /// The engine texture id; pass it to [Texture] (or use [CeyxDisplaySurfaceView]).
  final int textureId;
  int _width;
  int _height;
  int _textureWidth;
  int _textureHeight;
  bool _disposed = false;

  /// The frame extent: the top-left part of the backing image that is shown.
  int get width => _width;
  int get height => _height;

  /// The backing image extent; it changes (with a new engine handle) only
  /// when [resize] gets a frame that does not fit.
  int get textureWidth => _textureWidth;
  int get textureHeight => _textureHeight;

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
      final surface = CeyxDisplaySurface._(handle, textureId!, width, height);
      _live.add(surface);
      _engineHandles++;
      _logHandle('create', surface);
      return surface;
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

  /// Decodes the DNG or camera RAW file at [filePath] at full resolution
  /// straight into this surface and shows it. The GPU renders the frame in
  /// device memory and one GPU copy writes the surface: no pixel passes
  /// through host memory or the Dart heap.
  ///
  /// [exifOrientation] (1..8; any other value means 1) is applied by the
  /// decode kernel. When the surface extent is not the decoded (oriented)
  /// extent, the surface is resized to it and the decode runs again, so
  /// [width] and [height] are the image's afterwards.
  ///
  /// The decode runs on a background isolate; the future completes after the
  /// frame is presented. One decode per surface at a time: a call while
  /// another [decodeFile] on this surface is in flight throws [StateError].
  ///
  /// Throws [DngDecodeException] when the decode fails ([DngDecodeException
  /// .errorCode] is the native code), [CeyxDisplaySurfaceException] when the
  /// surface resize or present fails, and [CeyxShutdownException] once the
  /// app is closing.
  Future<void> decodeFile(String filePath, {int exifOrientation = 1}) async {
    _checkAlive();
    CeyxGpuShutdown.guardWork('CeyxDisplaySurface.decodeFile');
    if (_decodeInFlight != null) {
      throw StateError('CeyxDisplaySurface.decodeFile already in flight');
    }
    // Counted as native work so the idle release never runs under this decode
    // and its end starts the quiet window.
    final decode = CeyxDecodePool.shared.trackNativeWork(
      () => _decodeAndPresent(filePath, exifOrientation),
    );
    _decodeInFlight = decode;
    _decodesInFlight.add(decode);
    _ensureShutdownWaiter();
    try {
      await decode;
    } finally {
      _decodeInFlight = null;
      _decodesInFlight.remove(decode);
    }
  }

  Future<void> _decodeAndPresent(String filePath, int exifOrientation) async {
    final surfaceAddress = _handle.address;
    var (code, decodedWidth, decodedHeight) = await Isolate.run(
      () => _decodeIntoSurfaceOnWorker(filePath, exifOrientation, surfaceAddress),
    );
    if (code == CeyxDecodeIntoError.displaySurfaceExtentMismatch) {
      await resize(decodedWidth, decodedHeight);
      (code, decodedWidth, decodedHeight) = await Isolate.run(
        () => _decodeIntoSurfaceOnWorker(filePath, exifOrientation, surfaceAddress),
      );
    }
    if (code != 0) {
      throw DngDecodeException(
        code,
        'decode into display surface failed for $filePath '
        '(surface ${_width}x$_height, decoded ${decodedWidth}x$decodedHeight)',
      );
    }
    await present();
  }

  Future<void>? _decodeInFlight;

  // Every surface decode still running, so the exit-time GPU release waits
  // for them like it waits for the decode pools.
  static final Set<Future<void>> _decodesInFlight = {};
  static bool _shutdownWaiterRegistered = false;

  static void _ensureShutdownWaiter() {
    if (_shutdownWaiterRegistered) return;
    _shutdownWaiterRegistered = true;
    CeyxGpuShutdown.register((bound) async {
      final pending = Future.wait(
        _decodesInFlight.map((decode) => decode.then<void>((_) {}, onError: (_) {})),
      );
      return pending.then((_) => true).timeout(bound, onTimeout: () => false);
    });
  }

  /// Waits for the GPU writes and shows the frame.
  Future<void> present() async {
    _checkAlive();
    _check('present', _bindings.present(_handle));
    await _channel.invokeMethod<void>('frameAvailable', {'textureId': textureId});
  }

  /// Sets the frame extent; contents are undefined until the next write and
  /// [present]. A frame that fits the backing image keeps it (same engine
  /// handle, no engine call). Otherwise the image is replaced by one whose
  /// each edge is the larger of the old and the new, so frames of both
  /// orientations settle on one image, and the engine re-reads the handle.
  Future<void> resize(int width, int height) async {
    _checkAlive();
    final grows = width > _textureWidth || height > _textureHeight;
    if (grows) {
      final textureWidth = math.max(width, _textureWidth);
      final textureHeight = math.max(height, _textureHeight);
      _check('resize', _bindings.resize(_handle, textureWidth, textureHeight));
      _textureWidth = textureWidth;
      _textureHeight = textureHeight;
    }
    // Fits the backing image now: native only records the frame extent.
    _check('resize', _bindings.resize(_handle, width, height));
    _width = width;
    _height = height;
    if (grows) {
      _engineHandles++;
      _logHandle('grow', this);
      await _channel.invokeMethod<void>('refresh', {'textureId': textureId});
    }
  }

  /// Engine handles handed out on this isolate (one per [create], one per
  /// growing [resize]); the engine opens one GPU image per handle. Logged to
  /// stderr so a live run can count them.
  static int _engineHandles = 0;

  static void _logHandle(String event, CeyxDisplaySurface surface) {
    stderr.writeln(
      'ceyx display surface|ev=$event|texture=${surface._textureWidth}x'
      '${surface._textureHeight}|handles=$_engineHandles|live=${_live.length}',
    );
  }

  /// Unregisters the texture, then frees the native surface. The native
  /// surface is freed even when the unregister call fails; that error is
  /// rethrown after.
  Future<void> dispose() async {
    if (_disposed) return;
    _disposed = true;
    try {
      await _channel.invokeMethod<void>('unregister', {'textureId': textureId});
    } finally {
      _bindings.release(_handle);
      _live.remove(this);
    }
  }

  /// Surfaces created and not yet disposed. A surface has no GC safety net,
  /// so one missing [dispose] keeps its GPU image for the process lifetime;
  /// the shared test teardown fails a test that ends with this non-empty.
  static final Set<CeyxDisplaySurface> _live = <CeyxDisplaySurface>{};

  /// Live (created, not disposed) surfaces on this isolate.
  @visibleForTesting
  static Set<CeyxDisplaySurface> get debugLiveSurfaces =>
      Set<CeyxDisplaySurface>.unmodifiable(_live);

  @override
  String toString() =>
      'CeyxDisplaySurface(texture $textureId, ${_width}x$_height of '
      '${_textureWidth}x$_textureHeight, disposed: $_disposed)';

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
    this.frameKey,
  });

  final CeyxDisplaySurface surface;
  final BoxFit fit;
  final FilterQuality filterQuality;

  /// Key of the [RepaintBoundary] that holds the frame at the surface's own
  /// resolution, before [fit] scales it: `(frameKey.currentContext!
  /// .findRenderObject() as RenderRepaintBoundary).toImage()` reads the shown
  /// frame back pixel for pixel.
  final GlobalKey? frameKey;

  @override
  Widget build(BuildContext context) {
    return FittedBox(
      fit: fit,
      child: RepaintBoundary(
        key: frameKey,
        child: SizedBox(
          width: surface.width.toDouble(),
          height: surface.height.toDouble(),
          // The frame is the top-left part of a possibly larger backing image.
          child: ClipRect(
            child: OverflowBox(
              alignment: Alignment.topLeft,
              minWidth: surface.textureWidth.toDouble(),
              maxWidth: surface.textureWidth.toDouble(),
              minHeight: surface.textureHeight.toDouble(),
              maxHeight: surface.textureHeight.toDouble(),
              child: Texture(textureId: surface.textureId, filterQuality: filterQuality),
            ),
          ),
        ),
      ),
    );
  }
}
