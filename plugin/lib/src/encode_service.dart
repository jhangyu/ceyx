import 'dart:ffi' as ffi;
import 'dart:isolate';
import 'dart:typed_data';

import 'package:ffi/ffi.dart';
import 'package:meta/meta.dart';

import 'codec_format.dart';
import 'decode_pool.dart';
import 'dng_bindings.dart';
import 'encode_bindings.dart';
import 'encode_options.dart';
import 'gpu_shutdown.dart';

/// Error thrown when a native encode call fails. [errorCode] is one of
/// [CeyxEncodeErrorCode]; [errorName] mirrors the native
/// `ceyx_encode_error_name` spelling.
class CeyxEncodeException implements Exception {
  final int errorCode;
  final String errorName;

  CeyxEncodeException(this.errorCode, this.errorName);

  @override
  String toString() => 'CeyxEncodeException($errorCode $errorName)';
}

/// High-level RGBA8 -> JPEG/WebP encode service.
///
/// Both entry points run on a worker [Isolate] (via [Isolate.run]) so the
/// caller's isolate is never blocked by the native encode call, matching the
/// off-UI-isolate convention [DngDecoderService.decodeOnWorker] uses.
///
/// `rgba` crosses the isolate boundary as a [TransferableTypedData] rather
/// than as a raw [Uint8List] captured by the [Isolate.run] closure. This
/// matters because sending a live, still-mutable [Uint8List] as part of an
/// isolate message requires the VM to copy it under an isolate-group-wide
/// safepoint (every isolate in the group is paused while the copy happens).
/// [TransferableTypedData.fromList] performs its copy synchronously on the
/// calling isolate, *before* any cross-isolate message is sent, so the
/// message itself carries only a cheap transferable handle — no
/// group safepoint on the hot path. Note this is NOT a zero-copy transfer:
/// [TransferableTypedData.fromList] still copies bytes once (the caller's
/// `rgba` remains valid and unmodified afterwards, since `fromList` does not
/// detach/neuter the source list), it just avoids paying for that copy
/// through the isolate-message safepoint mechanism. The encoded result is
/// transferred back the same way. The returned [Uint8List] is fully
/// Dart-owned — no native pointer survives the call, so no [Finalizable]
/// bookkeeping is needed here (contrast [DngDecoderService]'s zero-copy
/// decode path).
class CeyxEncodeService {
  /// Optional explicit dylib path, bypassing the platform candidate search
  /// in [DngNativeBindings.load]. Primarily for tests.
  final String? _libraryPath;

  CeyxEncodeService({String? libraryPath}) : _libraryPath = libraryPath;

  /// Test-only: counts how many times an encode call actually spawned the
  /// worker isolate. Not reset automatically — callers should read the
  /// delta across a test case.
  @visibleForTesting
  static int debugIsolateSpawnCount = 0;

  /// Encodes `rgba` ([width] x [height], 4 bytes/pixel, tightly packed) as a
  /// baseline JPEG at [quality] (1..100; alpha is discarded).
  ///
  /// Throws [CeyxEncodeException] on any native encode failure.
  Future<Uint8List> encodeJpegNative(
    Uint8List rgba, {
    required int width,
    required int height,
    required int quality,
  }) {
    if (CeyxGpuShutdown.isClosing) {
      return Future.error(
        CeyxShutdownException('encodeJpegNative'),
        StackTrace.current,
      );
    }
    return _encode(
      rgba,
      width: width,
      height: height,
      quality: quality,
      isWebp: false,
    );
  }

  /// Same contract as [encodeJpegNative], producing a lossy WebP (alpha
  /// preserved). Throws [CeyxEncodeException] with
  /// [CeyxEncodeErrorCode.unsupported] when the native build was configured
  /// without libwebp.
  Future<Uint8List> encodeWebpNative(
    Uint8List rgba, {
    required int width,
    required int height,
    required int quality,
  }) {
    if (CeyxGpuShutdown.isClosing) {
      return Future.error(
        CeyxShutdownException('encodeWebpNative'),
        StackTrace.current,
      );
    }
    return _encode(
      rgba,
      width: width,
      height: height,
      quality: quality,
      isWebp: true,
    );
  }

  /// Encodes an RGBA8 frame that ALREADY lives in native memory, without the
  /// `TransferableTypedData.fromList` copy [encodeJpegNative] pays.
  ///
  /// Dispatched to an ALREADY-RUNNING [CeyxDecodePool] worker — this does NOT
  /// spawn a fresh [Isolate] (contrast [encodeJpegNative]/[encodeNative],
  /// which both spawn one per call). [debugIsolateSpawnCount] on THIS class
  /// therefore does not grow for this entry; [CeyxDecodePool.shared]'s own
  /// `debugIsolateSpawnCount` is the one that can grow, and only on the pool's
  /// warmup / respawn schedule, never per encode.
  ///
  /// [rgbaAddress] must be the address of a `width * height * 4` byte buffer
  /// that stays alive for the duration of the returned future — pass
  /// [keepAlive] (the `DngImage` or any [Finalizable] owning it) so the VM
  /// cannot collect the owner mid-encode.
  ///
  /// Throws [ArgumentError] when
  /// [rgbaAddress] is 0: that means the buffer is not native-backed, and the
  /// caller mis-wired [encodeJpegNative] instead of segfaulting on a bogus
  /// pointer.
  Future<Uint8List> encodeJpegFromNativeRgba({
    required int rgbaAddress,
    required int width,
    required int height,
    required int quality,
    ffi.Finalizable? keepAlive,
  }) async {
    CeyxGpuShutdown.guardWork('encodeJpegFromNativeRgba');
    if (rgbaAddress == 0) {
      throw ArgumentError.value(
        rgbaAddress,
        'rgbaAddress',
        'must be a live native buffer; use encodeJpegNative for Dart-heap '
            'bytes',
      );
    }
    final bytes = await CeyxDecodePool.shared.submitEncode(
      rgbaAddress: rgbaAddress,
      width: width,
      height: height,
      quality: quality,
    );
    // `keepAlive` is read here so the VM cannot treat the owner as
    // unreachable before the native encode above has finished reading its
    // buffer.
    _keepAlive(keepAlive);
    return bytes;
  }

  /// Direct-encode contract: encodes a PLANAR 4:2:0 frame that
  /// already lives in native memory at [srcAddress] as a baseline JPEG,
  /// without materialising it to rgba8 first. Mirrors
  /// [encodeJpegFromNativeRgba]'s zero-copy-input, pool-dispatched shape.
  ///
  /// [srcCapacity] is the real allocation size at [srcAddress] (see
  /// [ceyxOutputFormatByteCount] for the tight figure a caller sizing a fresh
  /// buffer should use; a pool-slot-backed buffer may be larger).
  ///
  /// Throws [ArgumentError] when [srcAddress] is 0.
  Future<Uint8List> encodeJpegFromNativeYuv420({
    required int srcAddress,
    required int srcCapacity,
    required int width,
    required int height,
    required int quality,
    ffi.Finalizable? keepAlive,
  }) async {
    CeyxGpuShutdown.guardWork('encodeJpegFromNativeYuv420');
    if (srcAddress == 0) {
      throw ArgumentError.value(
        srcAddress,
        'srcAddress',
        'must be a live native buffer',
      );
    }
    final bytes = await CeyxDecodePool.shared.submitEncodeYuv420(
      srcAddress: srcAddress,
      srcCapacity: srcCapacity,
      width: width,
      height: height,
      quality: quality,
    );
    // `keepAlive` is read here so the VM cannot treat the owner as
    // unreachable before the native encode above has finished reading its
    // buffer.
    _keepAlive(keepAlive);
    return bytes;
  }

  @pragma('vm:never-inline')
  static void _keepAlive(Object? o) {}

  Future<Uint8List> _encode(
    Uint8List rgba, {
    required int width,
    required int height,
    required int quality,
    required bool isWebp,
  }) async {
    final libraryPath = _libraryPath;
    debugIsolateSpawnCount++;
    final transferableRgba = TransferableTypedData.fromList([rgba]);
    final transferableResult = await Isolate.run(
      () => _encodeOnWorker(
        transferableRgba,
        width: width,
        height: height,
        quality: quality,
        libraryPath: libraryPath,
        isWebp: isWebp,
      ),
    );
    return transferableResult.materialize().asUint8List();
  }

  /// Worker-isolate entry point. Static so [Isolate.run] does not capture
  /// parent-isolate state (matches [DngDecoderService._decodeFileToTransferable]).
  ///
  /// Takes and returns [TransferableTypedData] rather than [Uint8List] so
  /// both the input pixels and the encoded output cross the isolate
  /// boundary without paying an isolate-message safepoint copy (see the
  /// class dartdoc).
  static TransferableTypedData _encodeOnWorker(
    TransferableTypedData rgbaTransfer, {
    required int width,
    required int height,
    required int quality,
    required String? libraryPath,
    required bool isWebp,
  }) {
    final rgba = rgbaTransfer.materialize().asUint8List();
    final lib = libraryPath == null
        ? DngNativeBindings.load().library
        : DngNativeBindings.fromPath(libraryPath).library;
    final bindings = CeyxEncodeBindings.fromLibrary(lib);

    final rgbaPointer = malloc<ffi.Uint8>(rgba.length);
    rgbaPointer.asTypedList(rgba.length).setAll(0, rgba);
    final outputPointer = calloc<ffi.Pointer<ffi.Uint8>>();
    final outputLengthPointer = calloc<ffi.Size>();

    try {
      final encode = isWebp ? bindings.webp : bindings.jpeg;
      final result = encode(
        rgbaPointer,
        width,
        height,
        quality,
        outputPointer,
        outputLengthPointer,
      );

      if (result != CeyxEncodeErrorCode.success) {
        // Contract: *out is NULL and *out_len is 0 on failure, so nothing to
        // free here.
        throw CeyxEncodeException(result, bindings.errorName(result));
      }

      final buffer = outputPointer.value;
      final encodedLength = outputLengthPointer.value;
      if (buffer == ffi.nullptr || encodedLength == 0) {
        throw CeyxEncodeException(
          CeyxEncodeErrorCode.encodeFailed,
          bindings.errorName(CeyxEncodeErrorCode.encodeFailed),
        );
      }

      try {
        final encoded = Uint8List.fromList(buffer.asTypedList(encodedLength));
        return TransferableTypedData.fromList([encoded]);
      } finally {
        bindings.free(buffer);
      }
    } finally {
      malloc.free(rgbaPointer);
      calloc.free(outputPointer);
      calloc.free(outputLengthPointer);
    }
  }

  /// Encodes `rgba` as [format]. Runs on a worker isolate, like the two
  /// legacy entry points.
  ///
  /// Throws [CeyxEncodeException] with [CeyxEncodeErrorCode.unsupported]
  /// when the codec was excluded from this platform's build.
  Future<Uint8List> encodeNative(
    Uint8List rgba, {
    required CeyxImageFormat format,
    required int width,
    required int height,
    int quality = 90,
    bool lossless = false,
    int effort = 0,
    Uint8List? exif,
    Uint8List? xmp,
    Uint8List? icc,
  }) async {
    CeyxGpuShutdown.guardWork('encodeNative');
    final libraryPath = _libraryPath;
    debugIsolateSpawnCount++;
    final transferableRgba = TransferableTypedData.fromList([rgba]);
    final transferableResult = await Isolate.run(
      () => _encodeGenericOnWorker(
        transferableRgba,
        format: format.value,
        width: width,
        height: height,
        quality: quality,
        lossless: lossless,
        effort: effort,
        exif: exif,
        xmp: xmp,
        icc: icc,
        libraryPath: libraryPath,
      ),
    );
    return transferableResult.materialize().asUint8List();
  }

  /// True when this build can encode [format]. Cheap: one native call, no
  /// encode. Returns false rather than throwing when the library cannot load.
  Future<bool> supports(CeyxImageFormat format) async {
    final libraryPath = _libraryPath;
    try {
      return await Isolate.run(() {
        final lib = libraryPath == null
            ? DngNativeBindings.load().library
            : DngNativeBindings.fromPath(libraryPath).library;
        return CeyxEncodeBindings.fromLibrary(lib).supports(format.value) == 1;
      });
    } catch (_) {
      return false;
    }
  }

  /// Worker-isolate entry point for [encodeNative]. Static so [Isolate.run]
  /// does not capture parent-isolate state (matches [_encodeOnWorker]).
  ///
  /// Allocates [CeyxEncodeOptions]/[CeyxEncodeMetadata] with `calloc`, sets
  /// `structSize` to `sizeOf<...>()`, copies the metadata buffers into native
  /// memory, calls through, copies the result into a Dart-owned [Uint8List],
  /// and frees everything in a `finally` -- including the native output
  /// buffer via [CeyxEncodeBindings.free], which is reused rather than
  /// re-looked-up.
  static TransferableTypedData _encodeGenericOnWorker(
    TransferableTypedData rgbaTransfer, {
    required int format,
    required int width,
    required int height,
    required int quality,
    required bool lossless,
    required int effort,
    required Uint8List? exif,
    required Uint8List? xmp,
    required Uint8List? icc,
    required String? libraryPath,
  }) {
    final rgba = rgbaTransfer.materialize().asUint8List();
    final lib = libraryPath == null
        ? DngNativeBindings.load().library
        : DngNativeBindings.fromPath(libraryPath).library;
    final bindings = CeyxEncodeBindings.fromLibrary(lib);

    final rgbaPointer = malloc<ffi.Uint8>(rgba.length);
    rgbaPointer.asTypedList(rgba.length).setAll(0, rgba);

    final optionsPointer = calloc<CeyxEncodeOptions>();
    optionsPointer.ref
      ..structSize = ffi.sizeOf<CeyxEncodeOptions>()
      ..quality = quality
      ..lossless = lossless ? 1 : 0
      ..effort = effort
      ..reserved0 = 0;

    final metadataPointer = calloc<CeyxEncodeMetadata>();
    ffi.Pointer<ffi.Uint8> exifPointer = ffi.nullptr;
    ffi.Pointer<ffi.Uint8> xmpPointer = ffi.nullptr;
    ffi.Pointer<ffi.Uint8> iccPointer = ffi.nullptr;
    if (exif != null && exif.isNotEmpty) {
      exifPointer = malloc<ffi.Uint8>(exif.length);
      exifPointer.asTypedList(exif.length).setAll(0, exif);
    }
    if (xmp != null && xmp.isNotEmpty) {
      xmpPointer = malloc<ffi.Uint8>(xmp.length);
      xmpPointer.asTypedList(xmp.length).setAll(0, xmp);
    }
    if (icc != null && icc.isNotEmpty) {
      iccPointer = malloc<ffi.Uint8>(icc.length);
      iccPointer.asTypedList(icc.length).setAll(0, icc);
    }
    metadataPointer.ref
      ..structSize = ffi.sizeOf<CeyxEncodeMetadata>()
      ..exif = exifPointer
      ..exifLen = exif?.length ?? 0
      ..xmp = xmpPointer
      ..xmpLen = xmp?.length ?? 0
      ..icc = iccPointer
      ..iccLen = icc?.length ?? 0;

    final outputPointer = calloc<ffi.Pointer<ffi.Uint8>>();
    final outputLengthPointer = calloc<ffi.Size>();

    try {
      final result = bindings.encode(
        format,
        rgbaPointer,
        width,
        height,
        optionsPointer,
        metadataPointer,
        outputPointer,
        outputLengthPointer,
      );

      if (result != CeyxEncodeErrorCode.success) {
        // Contract: *out is NULL and *out_len is 0 on failure, so nothing to
        // free here.
        throw CeyxEncodeException(result, bindings.errorName(result));
      }

      final buffer = outputPointer.value;
      final encodedLength = outputLengthPointer.value;
      if (buffer == ffi.nullptr || encodedLength == 0) {
        throw CeyxEncodeException(
          CeyxEncodeErrorCode.encodeFailed,
          bindings.errorName(CeyxEncodeErrorCode.encodeFailed),
        );
      }

      try {
        final encoded = Uint8List.fromList(buffer.asTypedList(encodedLength));
        return TransferableTypedData.fromList([encoded]);
      } finally {
        bindings.free(buffer);
      }
    } finally {
      malloc.free(rgbaPointer);
      if (exifPointer != ffi.nullptr) malloc.free(exifPointer);
      if (xmpPointer != ffi.nullptr) malloc.free(xmpPointer);
      if (iccPointer != ffi.nullptr) malloc.free(iccPointer);
      calloc.free(optionsPointer);
      calloc.free(metadataPointer);
      calloc.free(outputPointer);
      calloc.free(outputLengthPointer);
    }
  }
}
