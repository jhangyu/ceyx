// Shared worker-isolate body of CeyxStillDecoderService
//
// Library-internal: ceyx.dart exports nothing from this file. The two public
// services stay thin facades that keep their own names, signatures, exception
// types and null-on-failure contracts; only the mechanics they used to repeat
// line for line live here (dylib/bindings loading, the metadata probe, the
// native decode + copy + release sequence).
import 'dart:ffi';

import 'package:ffi/ffi.dart';

import 'dng_bindings.dart';
import 'encode_options.dart' show CeyxStillResult;

/// Extent + orientation of a still image's primary item. Structurally the
/// same record type as the public `CeyxStillProbe`.
typedef StillImageExtent = ({int width, int height, int orientation});

/// A route's metadata probe, already bound to its native symbol.
typedef StillProbeCall =
    int Function(
      Pointer<Utf8> path,
      Pointer<Uint32> width,
      Pointer<Uint32> height,
      Pointer<Int32> orientation,
    );

/// A route's decode, already bound to its native symbol.
typedef StillDecodeCall =
    int Function(
      Pointer<Utf8> path,
      int maxDimension,
      Pointer<CeyxStillResult> out,
    );

/// A route's release, already bound to its native symbol.
typedef StillReleaseCall = void Function(Pointer<CeyxStillResult> out);

/// Resolves one route's bindings from the SAME library `DngNativeBindings`
/// loads, so the package has one dylib search order. Never throws: a library
/// that fails to load yields null, because one route being undecodable must
/// not break the others.
TBindings? loadStillRouteBindings<TBindings>(
  String? libraryPath,
  TBindings Function(DynamicLibrary library) fromLibrary,
) {
  try {
    final dng = libraryPath == null
        ? DngNativeBindings.load()
        : DngNativeBindings.fromPath(libraryPath);
    return fromLibrary(dng.library);
  } catch (_) {
    return null;
  }
}

/// Metadata-only probe through [probe]. Returns null, never throws, when the
/// native side reports anything other than [successCode] or a zero extent.
StillImageExtent? probeStillImageExtent(
  String path,
  StillProbeCall probe,
  int successCode,
) {
  final pathPointer = path.toNativeUtf8();
  final width = calloc<Uint32>();
  final height = calloc<Uint32>();
  final orientation = calloc<Int32>();
  try {
    final returnCode = probe(pathPointer, width, height, orientation);
    if (returnCode != successCode) return null;
    if (width.value == 0 || height.value == 0) return null;
    return (
      width: width.value,
      height: height.value,
      orientation: orientation.value,
    );
  } finally {
    malloc.free(pathPointer);
    calloc.free(width);
    calloc.free(height);
    calloc.free(orientation);
  }
}

/// What one native decode produced, computed inside the worker isolate. Each
/// failure kind is distinct so each facade keeps its own error contract.
sealed class StillDecodeOutcome {
  const StillDecodeOutcome();
}

/// RGBA8 pixels in a worker-allocated native buffer (package:ffi `malloc`),
/// crossing the isolate boundary as an address only. The receiver MUST adopt
/// the address into its `CeyxNativeBufferPool` (`adoptUnpooled`), whose
/// release frees it with the matching allocator. The pixels never touch the
/// Dart heap.
final class StillDecodePixels extends StillDecodeOutcome {
  const StillDecodePixels({
    required this.address,
    required this.length,
    required this.width,
    required this.height,
    required this.orientation,
  });

  final int address;
  final int length;
  final int width;
  final int height;
  final int orientation;
}

/// The native decode returned [code] instead of the route's success code.
final class StillDecodeNativeError extends StillDecodeOutcome {
  const StillDecodeNativeError(this.code);

  final int code;
}

/// The native decode reported success but returned no pixel buffer.
final class StillDecodeNullBuffer extends StillDecodeOutcome {
  const StillDecodeNullBuffer();
}

/// The native buffer length disagrees with width * height * 4.
final class StillDecodeLengthMismatch extends StillDecodeOutcome {
  const StillDecodeLengthMismatch({
    required this.rgbaLength,
    required this.expectedLength,
  });

  final int rgbaLength;
  final int expectedLength;
}

/// Runs one native decode into a caller-owned result struct and moves the
/// pixels into a worker-allocated native buffer (see [StillDecodePixels]).
///
/// Checks run in the order both services always used: native return code,
/// then a null/empty buffer, then length == width * height * 4. Release order
/// matters: the native release frees the buffer and zeroes the struct, then
/// the struct itself is freed — freeing the struct first would leak the
/// buffer.
///
/// [CeyxStillResult] is the one native result layout, pinned by the plugin's
/// layout tests.
StillDecodeOutcome decodeStillImage(
  String path,
  int maxDimension,
  StillDecodeCall decode,
  StillReleaseCall release,
  int successCode,
) {
  final pathPointer = path.toNativeUtf8();
  final out = calloc<CeyxStillResult>();
  try {
    final returnCode = decode(pathPointer, maxDimension, out);
    final result = out.ref;
    if (returnCode != successCode) return StillDecodeNativeError(returnCode);
    if (result.rgba == nullptr || result.rgbaLen <= 0) {
      return const StillDecodeNullBuffer();
    }
    final expected = result.width * result.height * 4;
    if (result.rgbaLen != expected) {
      return StillDecodeLengthMismatch(
        rgbaLength: result.rgbaLen,
        expectedLength: expected,
      );
    }
    // Native-to-native move into a buffer the receiver adopts: the native
    // release below frees the codec's own buffer, so the pixels must leave it.
    // ponytail: one native memcpy until the still codecs decode straight into
    // a pool slot (needs a native decode-into entry for stills).
    final owned = malloc<Uint8>(result.rgbaLen);
    owned
        .asTypedList(result.rgbaLen)
        .setAll(0, result.rgba.asTypedList(result.rgbaLen));
    return StillDecodePixels(
      address: owned.address,
      length: result.rgbaLen,
      width: result.width,
      height: result.height,
      orientation: result.orientation,
    );
  } finally {
    release(out);
    calloc.free(out);
    malloc.free(pathPointer);
  }
}
