import 'dart:ffi' as ffi;

import 'package:ffi/ffi.dart';

import 'encode_options.dart';

/// FFI bindings for the compressed still-image encode surface in
/// `native/include/ceyx_encode_api.h`: the RGBA8 JPEG/WebP entries, the
/// generic multi-format entry, and the planar yuv420 JPEG entry.

typedef CeyxEncodeErrorNameNative =
    ffi.Pointer<Utf8> Function(ffi.Int32 code);
typedef CeyxEncodeErrorNameDart = ffi.Pointer<Utf8> Function(int code);

typedef CeyxEncodeJpegRgba8Native =
    ffi.Int32 Function(
      ffi.Pointer<ffi.Uint8> rgba,
      ffi.Int32 width,
      ffi.Int32 height,
      ffi.Int32 quality,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> out,
      ffi.Pointer<ffi.Size> outLen,
    );
typedef CeyxEncodeJpegRgba8Dart =
    int Function(
      ffi.Pointer<ffi.Uint8> rgba,
      int width,
      int height,
      int quality,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> out,
      ffi.Pointer<ffi.Size> outLen,
    );

typedef CeyxEncodeWebpRgba8Native = CeyxEncodeJpegRgba8Native;
typedef CeyxEncodeWebpRgba8Dart = CeyxEncodeJpegRgba8Dart;

typedef CeyxEncodeFreeNative = ffi.Void Function(ffi.Pointer<ffi.Uint8> buf);
typedef CeyxEncodeFreeDart = void Function(ffi.Pointer<ffi.Uint8> buf);

typedef CeyxEncodeSupportsNative = ffi.Int32 Function(ffi.Int32 format);
typedef CeyxEncodeSupportsDart = int Function(int format);

typedef CeyxEncodeRgba8Native =
    ffi.Int32 Function(
      ffi.Int32 format,
      ffi.Pointer<ffi.Uint8> rgba,
      ffi.Int32 width,
      ffi.Int32 height,
      ffi.Pointer<CeyxEncodeOptions> opts,
      ffi.Pointer<CeyxEncodeMetadata> meta,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> out,
      ffi.Pointer<ffi.Size> outLen,
    );
typedef CeyxEncodeRgba8Dart =
    int Function(
      int format,
      ffi.Pointer<ffi.Uint8> rgba,
      int width,
      int height,
      ffi.Pointer<CeyxEncodeOptions> opts,
      ffi.Pointer<CeyxEncodeMetadata> meta,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> out,
      ffi.Pointer<ffi.Size> outLen,
    );

/// Dart mirror of `CeyxEncodeErrorCode` (ceyx_encode_api.h). Any value or
/// spelling change there MUST be reflected here.
abstract final class CeyxEncodeErrorCode {
  static const int success = 0;
  static const int nullArg = -401;
  static const int badDimensions = -402;
  static const int badQuality = -403;
  static const int allocationFailed = -404;
  static const int encodeFailed = -405;
  static const int unsupported = -406;
  static const int unknownException = -407;
  /* --- appended 2026-08-30, codec expansion. Append-only: never renumber. --- */
  static const int badOptions = -408;
  static const int metadataRejected = -409;
  static const int badFormat = -410;
  static const int losslessUnsupported = -411;
  /* --- appended 2026-09-20, planar yuv420 encode. Append-only. --- */
  static const int badBufferSize = -412;
}

typedef CeyxEncodeJpegYuv420Native =
    ffi.Int32 Function(
      ffi.Pointer<ffi.Uint8> src,
      ffi.Size srcCapacity,
      ffi.Int32 width,
      ffi.Int32 height,
      ffi.Int32 quality,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> out,
      ffi.Pointer<ffi.Size> outLen,
    );
typedef CeyxEncodeJpegYuv420Dart =
    int Function(
      ffi.Pointer<ffi.Uint8> src,
      int srcCapacity,
      int width,
      int height,
      int quality,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> out,
      ffi.Pointer<ffi.Size> outLen,
    );

/// Bindings to the encode entry points of `dng_decoder_native`.
class CeyxEncodeBindings {
  /// Loads from the SAME library [DngNativeBindings] resolves, so there is
  /// one dylib search order in this package rather than several that can
  /// disagree about which copy got loaded.
  CeyxEncodeBindings.fromLibrary(ffi.DynamicLibrary lib)
    : jpeg = lib
          .lookupFunction<CeyxEncodeJpegRgba8Native, CeyxEncodeJpegRgba8Dart>(
            'ceyx_encode_jpeg_rgba8',
          ),
      webp = lib
          .lookupFunction<CeyxEncodeWebpRgba8Native, CeyxEncodeWebpRgba8Dart>(
            'ceyx_encode_webp_rgba8',
          ),
      free = lib.lookupFunction<CeyxEncodeFreeNative, CeyxEncodeFreeDart>(
        'ceyx_encode_free',
      ),
      _errorName = lib
          .lookupFunction<CeyxEncodeErrorNameNative, CeyxEncodeErrorNameDart>(
            'ceyx_encode_error_name',
          ),
      encode = lib.lookupFunction<CeyxEncodeRgba8Native, CeyxEncodeRgba8Dart>(
        'ceyx_encode_rgba8',
      ),
      supports = lib
          .lookupFunction<CeyxEncodeSupportsNative, CeyxEncodeSupportsDart>(
            'ceyx_encode_supports',
          ),
      jpegYuv420 = lib
          .lookupFunction<CeyxEncodeJpegYuv420Native, CeyxEncodeJpegYuv420Dart>(
            'ceyx_encode_jpeg_yuv420',
          );

  final CeyxEncodeJpegRgba8Dart jpeg;
  final CeyxEncodeWebpRgba8Dart webp;

  /// Releases a buffer handed out by any encoder in this class.
  final CeyxEncodeFreeDart free;
  final CeyxEncodeErrorNameDart _errorName;

  /// Generic multi-format encode (2026-08-30 codec expansion).
  final CeyxEncodeRgba8Dart encode;
  final CeyxEncodeSupportsDart supports;

  /// Planar yuv420 JPEG encode (2026-09-20 direct-encode contract).
  final CeyxEncodeJpegYuv420Dart jpegYuv420;

  /// Human-readable name for a [CeyxEncodeErrorCode] value, matching the
  /// native side's spelling for comparable log lines.
  String errorName(int code) => _errorName(code).toDartString();
}
