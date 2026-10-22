import 'dart:ffi' as ffi;

import 'package:ffi/ffi.dart';

import 'encode_options.dart';

/// FFI bindings for the still-image decode surface added in
/// `native/include/ceyx_still_api.h` (2026-08-30 codec expansion).

typedef CeyxStillDecodeSupportsNative = ffi.Int32 Function(ffi.Int32 format);
typedef CeyxStillDecodeSupportsDart = int Function(int format);

typedef CeyxStillProbeNative =
    ffi.Int32 Function(
      ffi.Pointer<Utf8> path,
      ffi.Int32 formatHint,
      ffi.Pointer<ffi.Uint32> width,
      ffi.Pointer<ffi.Uint32> height,
      ffi.Pointer<ffi.Int32> orientation,
    );
typedef CeyxStillProbeDart =
    int Function(
      ffi.Pointer<Utf8> path,
      int formatHint,
      ffi.Pointer<ffi.Uint32> width,
      ffi.Pointer<ffi.Uint32> height,
      ffi.Pointer<ffi.Int32> orientation,
    );

typedef CeyxStillDecodeRgbaNative =
    ffi.Int32 Function(
      ffi.Pointer<Utf8> path,
      ffi.Int32 formatHint,
      ffi.Int32 maxDim,
      ffi.Pointer<CeyxStillResult> out,
    );
typedef CeyxStillDecodeRgbaDart =
    int Function(
      ffi.Pointer<Utf8> path,
      int formatHint,
      int maxDim,
      ffi.Pointer<CeyxStillResult> out,
    );

typedef CeyxStillReleaseNative =
    ffi.Void Function(ffi.Pointer<CeyxStillResult> result);
typedef CeyxStillReleaseDart = void Function(
  ffi.Pointer<CeyxStillResult> result,
);

typedef CeyxStillErrorNameNative = ffi.Pointer<Utf8> Function(ffi.Int32 code);
typedef CeyxStillErrorNameDart = ffi.Pointer<Utf8> Function(int code);

/// Bindings to the still-decode entry points of `dng_decoder_native`.
class CeyxStillBindings {
  /// Loads from the SAME library [DngNativeBindings] resolves, so there is
  /// one dylib search order in this package rather than several that can
  /// disagree about which copy got loaded.
  CeyxStillBindings.fromLibrary(ffi.DynamicLibrary lib)
    : supports = lib
          .lookupFunction<
            CeyxStillDecodeSupportsNative,
            CeyxStillDecodeSupportsDart
          >('ceyx_still_decode_supports'),
      probe = lib.lookupFunction<CeyxStillProbeNative, CeyxStillProbeDart>(
        'ceyx_still_probe',
      ),
      decode = lib
          .lookupFunction<CeyxStillDecodeRgbaNative, CeyxStillDecodeRgbaDart>(
            'ceyx_still_decode_rgba',
          ),
      release = lib
          .lookupFunction<CeyxStillReleaseNative, CeyxStillReleaseDart>(
            'ceyx_still_release',
          ),
      _errorName = lib
          .lookupFunction<CeyxStillErrorNameNative, CeyxStillErrorNameDart>(
            'ceyx_still_error_name',
          );

  final CeyxStillDecodeSupportsDart supports;
  final CeyxStillProbeDart probe;
  final CeyxStillDecodeRgbaDart decode;
  final CeyxStillReleaseDart release;
  final CeyxStillErrorNameDart _errorName;

  /// Human-readable name for a `CeyxStillErrorCode` value, matching the
  /// native side's spelling for comparable log lines.
  String errorName(int code) => _errorName(code).toDartString();
}
