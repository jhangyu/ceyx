import 'dart:isolate';
import 'dart:typed_data';

import 'gpu_shutdown.dart';
import 'native_buffer_pool.dart';
import 'still_bindings.dart';
import 'still_error_codes.dart';
import 'still_worker.dart';

/// A decoded still image (HEIC/AVIF/WebP/JXL/JPEG): RGBA8 interleaved, held in
/// native memory owned by `CeyxNativeBufferPool`. [rgba] is an external view;
/// the pixels are never in the Dart heap. Call [releaseToPool] at end of
/// consumption, after which [rgba] MUST NOT be read.
class CeyxStillImage {
  CeyxStillImage({
    required this.rgba,
    required this.nativeAddress,
    required this.width,
    required this.height,
    required this.orientation,
    required void Function() onReleaseToPool,
  }) : _onReleaseToPool = onReleaseToPool;

  /// RGBA8 interleaved, length == width * height * 4.
  final Uint8List rgba;

  /// Address of the first byte of [rgba].
  final int nativeAddress;
  final int width;
  final int height;

  /// Always 1 -- see the orientation contract in `ceyx_still_api.h`: the
  /// decoder applies container transforms during decode, so these pixels are
  /// display-ready.
  final int orientation;

  final void Function() _onReleaseToPool;
  bool _released = false;

  /// Returns the native buffer to the pool. Idempotent.
  void releaseToPool() {
    if (_released) return;
    _released = true;
    _onReleaseToPool();
  }
}

/// Extent + orientation of a still image's primary item, read from metadata
/// only.
typedef CeyxStillProbe = ({int width, int height, int orientation});

/// High-level generic still-image decoding service.
///
/// Shape deliberately mirrors [DngDecoderService]: the same dylib search
/// order (it reuses `DngNativeBindings`' loader), the same worker-isolate
/// discipline (the worker moves pixels into a native buffer and only its
/// address crosses the isolate boundary; the receiver adopts it into the
/// native buffer pool).
/// Those shared mechanics live in still_worker.dart; this
/// class keeps its own contract -- null on every failure.
class CeyxStillDecoderService {
  CeyxStillDecoderService({String? libraryPath}) : _libraryPath = libraryPath;

  final String? _libraryPath;
  CeyxStillBindings? _bindings;
  bool _initialized = false;

  /// Never throws: a library that fails to load leaves the service
  /// unavailable.
  void _initialize() {
    if (_initialized) return;
    _initialized = true;
    _bindings = loadStillRouteBindings(
      _libraryPath,
      CeyxStillBindings.fromLibrary,
    );
  }

  /// Whether the native library (and with it the still-decode entry points)
  /// loaded.
  bool get stillDecodeAvailable {
    _initialize();
    return _bindings != null;
  }

  /// Metadata-only probe of the primary item.
  ///
  /// Returns null -- never throws -- when the route is unavailable or the
  /// native side reports an error.
  Future<CeyxStillProbe?> probeOnWorker(
    String path, {
    int formatHint = 0,
  }) async {
    if (!stillDecodeAvailable) return null;
    final libraryPath = _libraryPath;
    try {
      return await Isolate.run(
        () => _probeInIsolate(path, formatHint, libraryPath),
      );
    } catch (_) {
      return null;
    }
  }

  /// Decodes the primary/first frame on a worker isolate.
  ///
  /// [maxDim] caps the long edge; it is a request, not a guarantee -- read
  /// back [CeyxStillImage.width]/[CeyxStillImage.height].
  ///
  /// Returns null when the route is unavailable or the native side reports
  /// an error: the caller (Halcyon's image loader) never throws.
  Future<CeyxStillImage?> decodeOnWorker(
    String path, {
    int maxDim = 0,
    int formatHint = 0,
  }) async {
    CeyxGpuShutdown.guardWork('decodeOnWorker');
    if (!stillDecodeAvailable) return null;
    final libraryPath = _libraryPath;
    final requested = maxDim > 0 ? maxDim : 0;
    try {
      final pixels = await Isolate.run(
        () => _decodeInIsolate(path, formatHint, libraryPath, requested),
      );
      if (pixels == null) return null;
      final pool = CeyxNativeBufferPool.shared;
      final view = pool.viewOf(
        pool.adoptUnpooled(pixels.address, pixels.length),
        pixels.length,
      );
      return CeyxStillImage(
        rgba: view.bytes,
        nativeAddress: pixels.address,
        onReleaseToPool: view.release,
        width: pixels.width,
        height: pixels.height,
        orientation: pixels.orientation,
      );
    } catch (_) {
      return null;
    }
  }

  /// Static so [Isolate.run] cannot capture parent-isolate state.
  static CeyxStillProbe? _probeInIsolate(
    String path,
    int formatHint,
    String? libraryPath,
  ) {
    final bindings = loadStillRouteBindings(
      libraryPath,
      CeyxStillBindings.fromLibrary,
    );
    if (bindings == null) return null;
    return probeStillImageExtent(
      path,
      (pathPointer, width, height, orientation) =>
          bindings.probe(pathPointer, formatHint, width, height, orientation),
      CeyxStillErrorCode.success,
    );
  }

  static StillDecodePixels? _decodeInIsolate(
    String path,
    int formatHint,
    String? libraryPath,
    int maxDim,
  ) {
    final bindings = loadStillRouteBindings(
      libraryPath,
      CeyxStillBindings.fromLibrary,
    );
    if (bindings == null) return null;
    final outcome = decodeStillImage(
      path,
      maxDim,
      (pathPointer, maxDimension, out) =>
          bindings.decode(pathPointer, formatHint, maxDimension, out),
      bindings.release,
      CeyxStillErrorCode.success,
    );
    return outcome is StillDecodePixels ? outcome : null;
  }
}
