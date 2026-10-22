import 'dart:ffi' as ffi;
import 'dart:io';

import 'package:ffi/ffi.dart';
import 'package:meta/meta.dart';

import 'codec_format.dart';

/// Stands in for [DngNativeBindings.loadedLibraryPath] when NO library could
/// be opened at all. A sentinel rather than an empty string, because
/// [CeyxFormatUnsupportedException]'s reader needs to tell "a stale library
/// at this path" from "nothing was loaded" — the two have different fixes.
const String kCeyxNoLibraryLoaded = '<no native library loaded>';

/*
---
file_summary: "dart:ffi 綁定設定，處理不同平台的動態函式庫載入"
modules:
  - name: "DngResult"
    description: "Native C-API 對應的資料結構"
    lines: "6-24"
  - name: "Type Definitions"
    description: "C 函數簽名綁定"
    lines: "26-33"
  - name: "DngNativeBindings"
    description: "尋找並載入 dll/so/dylib 函式庫"
    lines: "36-107"
---
*/

/// FFI struct matching C `DngResult` from dng_ffi_api.h
final class DngResult extends ffi.Struct {
  external ffi.Pointer<ffi.Uint8> rgbaData;

  @ffi.Int32()
  external int width;

  @ffi.Int32()
  external int height;

  @ffi.Int32()
  external int errorCode;

  @ffi.Double()
  external double decodeMs;

  @ffi.Double()
  external double processMs;
}

/// C function signatures
typedef DngFreeResultNative = ffi.Void Function(ffi.Pointer<DngResult> result);
typedef DngFreeResultDart = void Function(ffi.Pointer<DngResult> result);

typedef DngDecoderWarmupForSizeNative =
    ffi.Int32 Function(ffi.Int32 width, ffi.Int32 height);
typedef DngDecoderWarmupForSizeDart = int Function(int width, int height);

// R3-3: VkPipelineCache persistence (Android/Vulkan only; native returns -1
// "unsupported" on other platforms/builds — see dng_ffi_api.h). Saving is
// native-internal (after warmup and after each decode).
typedef DngDecoderSetPipelineCachePathNative =
    ffi.Int32 Function(ffi.Pointer<Utf8> path);
typedef DngDecoderSetPipelineCachePathDart =
    int Function(ffi.Pointer<Utf8> path);

typedef DngDecoderPipelineCacheStatusNative = ffi.Int32 Function();
typedef DngDecoderPipelineCacheStatusDart = int Function();

typedef DngExtractPreviewJpegNative =
    ffi.Int32 Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> outBuffer,
      ffi.Pointer<ffi.Int32> outSize,
    );
typedef DngExtractPreviewJpegDart =
    int Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Pointer<ffi.Pointer<ffi.Uint8>> outBuffer,
      ffi.Pointer<ffi.Int32> outSize,
    );

typedef DngFreeBufferNative = ffi.Void Function(ffi.Pointer<ffi.Uint8> buffer);
typedef DngFreeBufferDart = void Function(ffi.Pointer<ffi.Uint8> buffer);

// R4 item 1: native decode-slot configuration.
typedef DngDecodeConfigureSlotsNative = ffi.Int32 Function(ffi.Int32 requested);
typedef DngDecodeConfigureSlotsDart = int Function(int requested);

typedef DngDecodeConfiguredSlotsNative = ffi.Int32 Function();
typedef DngDecodeConfiguredSlotsDart = int Function();

typedef DngDecodeRecommendedSlotsNative = ffi.Int32 Function(ffi.Int64 pixels);
typedef DngDecodeRecommendedSlotsDart = int Function(int pixels);

typedef DngDecodeRecommendationClassPixelsNative =
    ffi.Int64 Function(ffi.Int32 index);
typedef DngDecodeRecommendationClassPixelsDart = int Function(int index);

// R4 WP10 (AMENDMENT 3): ONE format-agnostic probe/decode-into pair.
// Signatures are FROZEN by plan A3.3; the native half is written against the
// same text.
//
// One pair, not two: the entries live in an ALWAYS-COMPILED translation unit
// (`native/src/ffi/ceyx_decode_into_ffi.cpp`, which no cmake EXCLUDE filter
// names), and the generic-RAW arm inside them is guarded in-source. So both
// symbols exist in every build configuration — including
// DNG_ENABLE_GENERIC_RAW=OFF, where a RAW input gets a clean
// kCeyxErrFormatUnsupportedInBuild from the probe instead of a missing symbol.
typedef CeyxProbeOutputSizeNative =
    ffi.Int32 Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Int32 maxDim,
      ffi.Pointer<ffi.Int32> outWidth,
      ffi.Pointer<ffi.Int32> outHeight,
    );
typedef CeyxProbeOutputSizeDart =
    int Function(
      ffi.Pointer<Utf8> filePath,
      int maxDim,
      ffi.Pointer<ffi.Int32> outWidth,
      ffi.Pointer<ffi.Int32> outHeight,
    );

typedef CeyxDecodeIntoBufferNative =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Int32 maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      ffi.Size dstCapacity,
    );
typedef CeyxDecodeIntoBufferDart =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      int maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      int dstCapacity,
    );

// Native-rotation spec Task 3: orientation-aware sibling of
// ceyx_decode_into_buffer (spec §1.3, native-rotation-spec.md).
typedef CeyxDecodeIntoBufferOrientedNative =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Int32 maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      ffi.Size dstCapacity,
      ffi.Int32 exifOrientation,
    );
typedef CeyxDecodeIntoBufferOrientedDart =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      int maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      int dstCapacity,
      int exifOrientation,
    );

// R4 (gpu-copy-elimination campaign): page-aligned allocator pair backing
// CeyxNativeBufferPool's POOLED allocations (native/include/ceyx_decode_into.h
// has the full contract).
typedef CeyxPoolAlignedAllocNative =
    ffi.Pointer<ffi.Uint8> Function(ffi.Size byteCount);
typedef CeyxPoolAlignedAllocDart =
    ffi.Pointer<ffi.Uint8> Function(int byteCount);

typedef CeyxPoolAlignedFreeNative =
    ffi.Void Function(ffi.Pointer<ffi.Uint8> ptr);
typedef CeyxPoolAlignedFreeDart = void Function(ffi.Pointer<ffi.Uint8> ptr);

// mem8 T1/T2 (SR-1): THE ONE NATIVE IDLE FUNNEL. A quiescent host asks the
// native side to release device regions of every arena lane above `floor`;
// the return value is the BYTE COUNT released (0 means "nothing to release",
// which is SUCCESS, not an error -- see native/include/raw_ffi_api.h).
typedef CeyxNativeIdleShrinkNative = ffi.Int64 Function(
  ffi.Int32 floor,
  ffi.Pointer<ffi.Pointer<ffi.Void>> idleSlots,
  ffi.Pointer<ffi.Uint64> idleSlotBytes,
  ffi.Int32 idleSlotCount,
);
typedef CeyxNativeIdleShrinkDart = int Function(
  int floor,
  ffi.Pointer<ffi.Pointer<ffi.Void>> idleSlots,
  ffi.Pointer<ffi.Uint64> idleSlotBytes,
  int idleSlotCount,
);

/// `void ceyx_native_release_gpu(void)` (IC9): TERMINAL release of the native
/// GPU context at process exit. Called once, at decode quiescence, as the last
/// ceyx call; a no-op without a GPU context. See `CeyxGpuShutdown`.
typedef CeyxNativeReleaseGpuNative = ffi.Void Function();
typedef CeyxNativeReleaseGpuDart = void Function();

// M4.3 (fork A2): total physical RAM, 0 when unreadable.
typedef CeyxPhysicalMemoryBytesNative = ffi.Int64 Function();
typedef CeyxPhysicalMemoryBytesDart = int Function();

// mem8 T14 (SR-9b): the FORMAT-TAKING siblings of the three format-agnostic
// decode-into entries, frozen by T12.0 in native/include/raw_ffi_api.h. The
// originals are UNCHANGED and remain rgba8 (R-B), so this block is additive:
// format selection is a host-side choice of WHICH ENTRY to call.
//
// `out_planes` (CeyxYuv420PlaneDescriptor*) may be NULL, and Dart always
// passes null: the plane layout is fixed by contract (single contiguous
// allocation, plane order Y/Cb/Cr, tightly packed, chroma ceil(w/2) x
// ceil(h/2)), so there is nothing for Dart to learn from the descriptor that
// ceyxOutputFormatByteCount does not already state. Typed as Pointer<Void>
// for the same reason — mirroring the struct would create a second source of
// truth for a shape nobody reads.
typedef CeyxProbeOutputSizeFormatNative =
    ffi.Int32 Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Int32 maxDim,
      ffi.Int32 outputFormat,
      ffi.Pointer<ffi.Int32> outWidth,
      ffi.Pointer<ffi.Int32> outHeight,
      ffi.Pointer<ffi.Int64> outByteCount,
    );
typedef CeyxProbeOutputSizeFormatDart =
    int Function(
      ffi.Pointer<Utf8> filePath,
      int maxDim,
      int outputFormat,
      ffi.Pointer<ffi.Int32> outWidth,
      ffi.Pointer<ffi.Int32> outHeight,
      ffi.Pointer<ffi.Int64> outByteCount,
    );

typedef CeyxDecodeIntoBufferFormatNative =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Int32 maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      ffi.Size dstCapacity,
      ffi.Int32 outputFormat,
      ffi.Pointer<ffi.Void> outPlanes,
    );
typedef CeyxDecodeIntoBufferFormatDart =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      int maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      int dstCapacity,
      int outputFormat,
      ffi.Pointer<ffi.Void> outPlanes,
    );

typedef CeyxDecodeIntoBufferOrientedFormatNative =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      ffi.Int32 maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      ffi.Size dstCapacity,
      ffi.Int32 exifOrientation,
      ffi.Int32 outputFormat,
      ffi.Pointer<ffi.Void> outPlanes,
    );
typedef CeyxDecodeIntoBufferOrientedFormatDart =
    ffi.Pointer<DngResult> Function(
      ffi.Pointer<Utf8> filePath,
      int maxDim,
      ffi.Pointer<ffi.Uint8> dst,
      int dstCapacity,
      int exifOrientation,
      int outputFormat,
      ffi.Pointer<ffi.Void> outPlanes,
    );

// The SINGLE yuv420 -> RGBA8 upconvert implementation (SR-11, T13). Dart
// binds it; Dart never open-codes one. Returns 0, kCeyxErrDstTooSmall, or -1.
typedef CeyxYuv420ToRgba8Native =
    ffi.Int32 Function(
      ffi.Pointer<ffi.Uint8> src,
      ffi.Size srcCapacity,
      ffi.Pointer<ffi.Uint8> dst,
      ffi.Size dstCapacity,
      ffi.Int32 width,
      ffi.Int32 height,
    );
typedef CeyxYuv420ToRgba8Dart =
    int Function(
      ffi.Pointer<ffi.Uint8> src,
      int srcCapacity,
      ffi.Pointer<ffi.Uint8> dst,
      int dstCapacity,
      int width,
      int height,
    );

/// Bindings to the native dng_decoder_native library
class DngNativeBindings {
  final ffi.DynamicLibrary _lib;

  late final DngDecodeConfigureSlotsDart dngDecodeConfigureSlots;
  late final DngDecodeConfiguredSlotsDart _dngDecodeConfiguredSlots;
  late final DngDecodeRecommendedSlotsDart _dngDecodeRecommendedSlots;
  late final DngDecodeRecommendationClassPixelsDart
  _dngDecodeRecommendationClassPixels;

  /// R4 WP10 metadata-only output-extent probe. Format-agnostic: the native
  /// side routes DNG vs generic-RAW internally.
  late final CeyxProbeOutputSizeDart ceyxProbeOutputSize;

  /// R4 WP10 decode-into-caller-buffer entry. Format-agnostic, as above.
  late final CeyxDecodeIntoBufferDart ceyxDecodeIntoBuffer;

  /// Native-rotation `ceyx_decode_into_buffer_oriented` entry.
  late final CeyxDecodeIntoBufferOrientedDart ceyxDecodeIntoBufferOriented;

  /// R4 page-aligned pool allocator and its matching free
  /// (see native/include/ceyx_decode_into.h).
  late final CeyxPoolAlignedAllocDart ceyxPoolAlignedAlloc;
  late final CeyxPoolAlignedFreeDart ceyxPoolAlignedFree;

  /// mem8 T1 arena idle-release funnel (`ceyx_native_idle_shrink`).
  late final CeyxNativeIdleShrinkDart ceyxNativeIdleShrink;

  /// Terminal exit-time GPU release (`ceyx_native_release_gpu`).
  late final CeyxNativeReleaseGpuDart ceyxNativeReleaseGpu;

  /// `ceyx_physical_memory_bytes`: total physical RAM, 0 when unreadable.
  late final CeyxPhysicalMemoryBytesDart ceyxPhysicalMemoryBytes;

  // --- mem8 T14: the yuv420 arm ------------------------------------------

  /// Format-aware probe.
  late final CeyxProbeOutputSizeFormatDart ceyxProbeOutputSizeFormat;

  /// Format-aware decode-into entry.
  late final CeyxDecodeIntoBufferFormatDart ceyxDecodeIntoBufferFormat;

  /// Format-aware oriented decode-into entry.
  late final CeyxDecodeIntoBufferOrientedFormatDart
  ceyxDecodeIntoBufferOrientedFormat;

  /// The single native yuv420 -> RGBA8 upconvert (SR-11). The ONLY guarded
  /// lookup in this class, because its absence comes from a real build
  /// option, not from an older library: the symbol is compiled from
  /// native/src/ffi/raw_ffi_api.cpp, which native/cmake/pipeline.cmake drops
  /// when DNG_ENABLE_GENERIC_RAW=OFF. Null in such a build.
  late final CeyxYuv420ToRgba8Dart? ceyxYuv420ToRgba8;

  /// Whether this library exports T13's upconvert (false only in a
  /// DNG_ENABLE_GENERIC_RAW=OFF build).
  bool get yuv420UpconvertAvailable => ceyxYuv420ToRgba8 != null;

  late final DngDecoderWarmupForSizeDart dngDecoderWarmupForSize;
  // R3-3: pipeline cache persistence controls.
  late final DngDecoderSetPipelineCachePathDart dngDecoderSetPipelineCachePath;
  late final DngDecoderPipelineCacheStatusDart dngDecoderPipelineCacheStatus;
  late final DngFreeResultDart dngFreeResult;

  late final DngExtractPreviewJpegDart extractPreviewJpeg;
  late final DngFreeBufferDart freeBuffer;

  /// Pointer to the C `dng_free_result` function for NativeFinalizer (if we were finalizing the whole result)
  late final ffi.Pointer<ffi.NativeFunction<DngFreeResultNative>>
  dngFreeResultPtr;

  /// Absolute path of the image this instance was actually loaded from, for
  /// [CeyxFormatUnsupportedException]'s third field.
  ///
  /// Asked of the LOADER (dladdr / GetModuleFileName), not reconstructed from
  /// a candidate string: the first candidate is a bare filename that the
  /// dynamic loader resolves through its own search paths, so the candidate
  /// says nothing about which copy was opened — and "a stale copy at a path
  /// nobody checked" is the exact condition the exception exists to report.
  /// Computed once, lazily, because it costs an FFI round trip.
  late final String loadedLibraryPath = _resolvedImagePath(_lib, '');

  /// The slot count the native layer is currently configured for.
  int configuredSlots() => _dngDecodeConfiguredSlots();

  /// ADVISORY (ruling r-6): slots this machine is recommended to run for a
  /// frame of [pixels]; pass 0 for the default 61 MP sizing frame. Nothing
  /// clamps against this — it is for display only.
  int recommendedSlotsForPixels(int pixels) =>
      _dngDecodeRecommendedSlots(pixels);

  /// Pixel count of recommendation class [index] (0 = 24 MP, 1 = 61 MP,
  /// 2 = 108 MP), so the host need not hardcode the frame sizes.
  int recommendationClassPixels(int index) =>
      _dngDecodeRecommendationClassPixels(index);

  /// The resolved native library, so sibling binding sets (still, encode) can
  /// attach to the SAME image instead of re-running the candidate search and
  /// possibly loading a different copy.
  ffi.DynamicLibrary get library => _lib;

  DngNativeBindings._(this._lib) {
    dngDecodeConfigureSlots = _lib
        .lookupFunction<
          DngDecodeConfigureSlotsNative,
          DngDecodeConfigureSlotsDart
        >('dng_decode_configure_slots');
    _dngDecodeConfiguredSlots = _lib
        .lookupFunction<
          DngDecodeConfiguredSlotsNative,
          DngDecodeConfiguredSlotsDart
        >('dng_decode_configured_slots');
    _dngDecodeRecommendedSlots = _lib
        .lookupFunction<
          DngDecodeRecommendedSlotsNative,
          DngDecodeRecommendedSlotsDart
        >('dng_decode_recommended_slots_for_pixels');
    _dngDecodeRecommendationClassPixels = _lib
        .lookupFunction<
          DngDecodeRecommendationClassPixelsNative,
          DngDecodeRecommendationClassPixelsDart
        >('dng_decode_recommendation_class_pixels');

    ceyxProbeOutputSize = _lib
        .lookupFunction<CeyxProbeOutputSizeNative, CeyxProbeOutputSizeDart>(
          'ceyx_probe_output_size',
        );
    ceyxDecodeIntoBuffer = _lib
        .lookupFunction<CeyxDecodeIntoBufferNative, CeyxDecodeIntoBufferDart>(
          'ceyx_decode_into_buffer',
        );
    ceyxDecodeIntoBufferOriented = _lib
        .lookupFunction<
          CeyxDecodeIntoBufferOrientedNative,
          CeyxDecodeIntoBufferOrientedDart
        >('ceyx_decode_into_buffer_oriented');

    ceyxPoolAlignedAlloc = _lib
        .lookupFunction<CeyxPoolAlignedAllocNative, CeyxPoolAlignedAllocDart>(
          'ceyx_pool_aligned_alloc',
        );
    ceyxPoolAlignedFree = _lib
        .lookupFunction<CeyxPoolAlignedFreeNative, CeyxPoolAlignedFreeDart>(
          'ceyx_pool_aligned_free',
        );

    ceyxNativeIdleShrink = _lib
        .lookupFunction<CeyxNativeIdleShrinkNative, CeyxNativeIdleShrinkDart>(
          'ceyx_native_idle_shrink',
        );
    ceyxNativeReleaseGpu = _lib
        .lookupFunction<CeyxNativeReleaseGpuNative, CeyxNativeReleaseGpuDart>(
          'ceyx_native_release_gpu',
        );
    ceyxPhysicalMemoryBytes = _lib
        .lookupFunction<
          CeyxPhysicalMemoryBytesNative,
          CeyxPhysicalMemoryBytesDart
        >('ceyx_physical_memory_bytes');

    ceyxProbeOutputSizeFormat = _lib
        .lookupFunction<
          CeyxProbeOutputSizeFormatNative,
          CeyxProbeOutputSizeFormatDart
        >('ceyx_probe_output_size_format');
    ceyxDecodeIntoBufferFormat = _lib
        .lookupFunction<
          CeyxDecodeIntoBufferFormatNative,
          CeyxDecodeIntoBufferFormatDart
        >('ceyx_decode_into_buffer_format');
    ceyxDecodeIntoBufferOrientedFormat = _lib
        .lookupFunction<
          CeyxDecodeIntoBufferOrientedFormatNative,
          CeyxDecodeIntoBufferOrientedFormatDart
        >('ceyx_decode_into_buffer_oriented_format');

    // Guarded: see [ceyxYuv420ToRgba8] for the build option that drops it.
    CeyxYuv420ToRgba8Dart? yuv420ToRgba8;
    try {
      yuv420ToRgba8 = _lib
          .lookupFunction<CeyxYuv420ToRgba8Native, CeyxYuv420ToRgba8Dart>(
            'ceyx_yuv420_to_rgba8',
          );
    } catch (_) {
      yuv420ToRgba8 = null;
    }
    ceyxYuv420ToRgba8 = yuv420ToRgba8;

    dngDecoderWarmupForSize = _lib
        .lookupFunction<
          DngDecoderWarmupForSizeNative,
          DngDecoderWarmupForSizeDart
        >('dng_decoder_warmup_for_size');

    // R3-3: pipeline cache persistence controls.
    dngDecoderSetPipelineCachePath = _lib
        .lookupFunction<
          DngDecoderSetPipelineCachePathNative,
          DngDecoderSetPipelineCachePathDart
        >('dng_decoder_set_pipeline_cache_path');
    dngDecoderPipelineCacheStatus = _lib
        .lookupFunction<
          DngDecoderPipelineCacheStatusNative,
          DngDecoderPipelineCacheStatusDart
        >('dng_decoder_pipeline_cache_status');

    dngFreeResult = _lib.lookupFunction<DngFreeResultNative, DngFreeResultDart>(
      'dng_free_result',
    );

    dngFreeResultPtr = _lib.lookup<ffi.NativeFunction<DngFreeResultNative>>(
      'dng_free_result',
    );

    extractPreviewJpeg = _lib
        .lookup<ffi.NativeFunction<DngExtractPreviewJpegNative>>(
          'dng_extract_preview_jpeg',
        )
        .asFunction();
    freeBuffer = _lib
        .lookup<ffi.NativeFunction<DngFreeBufferNative>>('dng_free_buffer')
        .asFunction();
  }

  /// Try to open dylib from a list of candidate paths.
  /// Returns the first one that loads successfully, or throws.
  /// W5 (L-10): logs the successfully loaded path to stderr for diagnostics.
  ///
  /// 2026-08-17 (D4): the previous version kept only the LAST candidate's
  /// error, which hides the real failure. A candidate that exists but whose
  /// *dependencies* cannot be resolved (e.g. an absolute /opt/homebrew dep
  /// blocked by App Sandbox) fails with a completely different message than a
  /// candidate that is simply absent — and it was the discarded one. Every
  /// candidate now reports its own error string.
  static ffi.DynamicLibrary _openFirst(List<String> paths) {
    final errors = <String>[];
    for (final path in paths) {
      try {
        final lib = ffi.DynamicLibrary.open(path);
        // W5 (L-10): log the loaded path so dylib provenance is traceable.
        // D4: print the RESOLVED absolute path, not the candidate string —
        // downstream needs to know which copy actually got loaded.
        stderr.writeln(
          '[DngNativeBindings] loaded: ${_resolvedImagePath(lib, path)}',
        );
        return lib;
      } catch (e) {
        errors.add('  $path\n    -> $e');
        continue;
      }
    }
    throw StateError(
      'Could not load native library. Tried ${paths.length} candidate(s), '
      'each with its own error:\n'
      '${errors.join('\n')}',
    );
  }

  /// Test-only entry point for [_openFirst]. Not part of the public API and
  /// not exported by the package barrel; exists so the per-candidate error
  /// reporting stays covered by a runnable check.
  static ffi.DynamicLibrary openFirstForTesting(List<String> paths) =>
      _openFirst(paths);

  /// Load bindings from an explicit dylib path, bypassing the
  /// platform-specific candidate search in [load]. Useful for host apps with
  /// non-standard library layouts, and for tests that need a specific dylib
  /// without depending on the app-bundle / script-relative search paths that
  /// only resolve at runtime.
  factory DngNativeBindings.fromPath(String path) =>
      DngNativeBindings._(_openFirst([path]));

  /// Best-effort ABSOLUTE path of the image that [lib] was actually loaded
  /// from, for logging only.
  ///
  /// D4 (2026-08-17): the candidate string is not good enough. The first
  /// candidate is the bare name `libdng_decoder_native.dylib`, which dyld
  /// resolves through its own search paths — so logging the candidate tells a
  /// downstream integrator nothing about which copy got loaded (this exact
  /// ambiguity produced an unsatisfiable acceptance criterion downstream).
  /// We ask the loader instead, via `dladdr` on a symbol of the freshly opened
  /// library, and only fall back to path arithmetic.
  static String _resolvedImagePath(ffi.DynamicLibrary lib, String candidate) {
    final viaLoader = Platform.isWindows
        ? _imagePathViaGetModuleFileName(lib)
        : _imagePathViaDladdr(lib);
    if (viaLoader != null) return viaLoader;
    if (!candidate.contains('/')) return candidate;
    try {
      return File(candidate).absolute.resolveSymbolicLinksSync();
    } catch (_) {
      return candidate;
    }
  }

  /// Resolve the on-disk path of an opened library via `dladdr` (POSIX only).
  /// Returns null if anything goes wrong — this is diagnostics, never fatal.
  static String? _imagePathViaDladdr(ffi.DynamicLibrary lib) {
    ffi.Pointer<ffi.Pointer<ffi.Void>>? info;
    try {
      // Any symbol belonging to the library identifies its image.
      ffi.Pointer<ffi.Void>? probe;
      for (final symbol in const [
        'ceyx_decode_into_buffer',
        'dng_free_buffer',
      ]) {
        try {
          probe = lib.lookup<ffi.Void>(symbol);
          break;
        } catch (_) {
          continue;
        }
      }
      if (probe == null) return null;

      final dladdr = ffi.DynamicLibrary.process().lookupFunction<
          ffi.Int Function(
              ffi.Pointer<ffi.Void>, ffi.Pointer<ffi.Pointer<ffi.Void>>),
          int Function(ffi.Pointer<ffi.Void>,
              ffi.Pointer<ffi.Pointer<ffi.Void>>)>('dladdr');

      // Dl_info = { const char* dli_fname; void* dli_fbase;
      //             const char* dli_sname; void* dli_saddr; }
      info = calloc<ffi.Pointer<ffi.Void>>(4);
      if (dladdr(probe, info) == 0) return null;
      final fname = info[0];
      if (fname == ffi.nullptr) return null;
      return fname.cast<Utf8>().toDartString();
    } catch (_) {
      return null;
    } finally {
      if (info != null) calloc.free(info);
    }
  }

  /// Resolve the on-disk path of an opened library on Windows via
  /// `GetModuleHandleExW` + `GetModuleFileNameW` (win32 only). Returns null
  /// on any failure — this is diagnostics, never fatal, same contract as
  /// [_imagePathViaDladdr].
  static String? _imagePathViaGetModuleFileName(ffi.DynamicLibrary lib) {
    const getModuleHandleExFlagFromAddress = 0x00000004;
    const getModuleHandleExFlagUnchangedRefcount = 0x00000002;
    ffi.Pointer<ffi.IntPtr>? hModule;
    ffi.Pointer<ffi.Uint16>? buffer;
    try {
      // Any symbol belonging to the library identifies its image.
      ffi.Pointer<ffi.Void>? probe;
      for (final symbol in const [
        'ceyx_decode_into_buffer',
        'dng_free_buffer',
      ]) {
        try {
          probe = lib.lookup<ffi.Void>(symbol);
          break;
        } catch (_) {
          continue;
        }
      }
      if (probe == null) return null;

      final kernel32 = ffi.DynamicLibrary.open('kernel32.dll');
      final getModuleHandleExW = kernel32.lookupFunction<
          ffi.Int32 Function(ffi.Uint32, ffi.Pointer<ffi.Void>,
              ffi.Pointer<ffi.IntPtr>),
          int Function(int, ffi.Pointer<ffi.Void>,
              ffi.Pointer<ffi.IntPtr>)>('GetModuleHandleExW');
      final getModuleFileNameW = kernel32.lookupFunction<
          ffi.Uint32 Function(
              ffi.IntPtr, ffi.Pointer<ffi.Uint16>, ffi.Uint32),
          int Function(
              int, ffi.Pointer<ffi.Uint16>, int)>('GetModuleFileNameW');

      hModule = calloc<ffi.IntPtr>();
      final ok = getModuleHandleExW(
        getModuleHandleExFlagFromAddress |
            getModuleHandleExFlagUnchangedRefcount,
        probe.cast<ffi.Void>(),
        hModule,
      );
      if (ok == 0) return null;

      const bufferLength = 32768;
      buffer = calloc<ffi.Uint16>(bufferLength);
      final len =
          getModuleFileNameW(hModule.value, buffer, bufferLength);
      if (len == 0) return null;
      return String.fromCharCodes(buffer.asTypedList(len));
    } catch (_) {
      return null;
    } finally {
      if (hModule != null) calloc.free(hModule);
      if (buffer != null) calloc.free(buffer);
    }
  }

  /// Platform-specific native library file name.
  static String _libraryFileName() {
    if (Platform.isMacOS) return 'libdng_decoder_native.dylib';
    if (Platform.isWindows) return 'dng_decoder_native.dll';
    return 'libdng_decoder_native.so';
  }

  /// Build the ordered candidate list for [fileName] on the current
  /// platform. One control flow for every platform, with per-platform
  /// *data* only (WI-11, S-C1/S-C2).
  ///
  /// Priority:
  ///   1. System default (bare file name — OS-native search, e.g.
  ///      DYLD_LIBRARY_PATH / PATH / LD_LIBRARY_PATH)
  ///   2. Executable-relative — production distribution location:
  ///      macOS app bundle Frameworks/ (`$execDir/../Frameworks/<name>`,
  ///      kept verbatim from the pre-WI-11 macOS-only path); elsewhere
  ///      `$execDir/<name>`, which is where Flutter places
  ///      `PLUGIN_BUNDLED_LIBRARIES` on Windows, plus a Linux-only
  ///      `$execDir/lib/<name>` variant for the `lib/`-relative layout.
  ///   3. `DNG_NATIVE_BUILD_DIR` env override — CI / custom build
  ///      directories. Not Apple-specific: it is a property of the build,
  ///      not of the OS, so every platform honours it when set.
  ///   4. Platform.script-relative — `dart run` from repo root.
  ///
  /// 2026-08-21 (D1): the former candidate 5, a pair of absolute
  /// $HOME/project/... dev paths gated behind DNG_DEV_FALLBACK, is gone.
  static List<String> _candidatesFor(
    String fileName, {
    Map<String, String>? environment,
  }) {
    final env = environment ?? Platform.environment;
    final execDir = File(Platform.resolvedExecutable).parent.path;

    // Resolve the script-relative candidates (repo layout). When running
    // `dart run bin/benchmark_*.dart` the script is at
    // <repo>/app/bin/benchmark_*.dart → parent = <repo>/app/bin, and
    // native/ sits at the repo root (2026-08-26 layout move), so the repo
    // root is TWO levels up: ../../native/{dist,build}.
    final scriptDir = Platform.script.toFilePath(windows: false);
    final scriptParent = File(scriptDir).parent.path;
    final scriptRelativeDist =
        File('$scriptParent/../../native/dist/$fileName').path;
    final scriptRelativeBuild =
        File('$scriptParent/../../native/build/$fileName').path;

    // DNG_NATIVE_BUILD_DIR env override (path to the CMake build
    // directory). Read once above the platform switch so every platform
    // honours it (WI-11 step 11.2, S-C2).
    final nativeBuildDir = env['DNG_NATIVE_BUILD_DIR'];

    return [
      // 1. System default
      fileName,
      // 2. Executable-relative (app bundle / plugin-bundled location)
      if (Platform.isMacOS)
        '$execDir/../Frameworks/$fileName'
      else ...[
        '$execDir/$fileName',
        if (Platform.isLinux) '$execDir/lib/$fileName',
      ],
      // 3. Env override: DNG_NATIVE_BUILD_DIR (CI / custom build dir)
      if (nativeBuildDir != null) '$nativeBuildDir/$fileName',
      // 4a. Script-relative: dist artifact (dart run scenario)
      scriptRelativeDist,
      // 4b. Script-relative: CMake build cache (dart run scenario)
      scriptRelativeBuild,
    ];
  }

  /// Test-only entry point for [_candidatesFor]. Not part of the public API
  /// and not exported by the package barrel; same pattern and justification
  /// as [openFirstForTesting].
  static List<String> candidatesForTesting(
    String fileName, {
    Map<String, String>? environment,
  }) =>
      _candidatesFor(fileName, environment: environment);

  /// Load the native library based on the current platform
  factory DngNativeBindings() => DngNativeBindings.load();

  /// Load the native library based on the current platform
  factory DngNativeBindings.load() {
    final ffi.DynamicLibrary lib;

    if (Platform.isIOS) {
      // iOS statically links the native library — no candidate list to
      // search, this is a data difference the WI-11 clause permits.
      lib = ffi.DynamicLibrary.process();
    } else if (Platform.isMacOS ||
        Platform.isWindows ||
        Platform.isLinux ||
        Platform.isAndroid) {
      lib = _openFirst(_candidatesFor(_libraryFileName()));
    } else {
      throw UnsupportedError(
        'DngNativeBindings: unsupported platform ${Platform.operatingSystem}',
      );
    }

    return DngNativeBindings._(lib);
  }
}

// --- mem8 T14: the single upconvert binding (SR-11) -----------------------

/// Process-wide resolution latch for the top-level [ceyxYuv420ToRgba8].
///
/// Mirrors `CeyxNativeBufferPool`'s latch rather than inventing a second
/// policy: one attempt per process, a failure to open the library is "not
/// present" (a plain Dart test process has no dylib), and a test resets it.
DngNativeBindings? _sharedBindings;
bool _sharedBindingsAttempted = false;

/// Test-only override for the resolution above.
@visibleForTesting
DngNativeBindings? debugSharedBindingsOverride;

DngNativeBindings? _resolveSharedBindings() {
  final override = debugSharedBindingsOverride;
  if (override != null) return override;
  if (_sharedBindingsAttempted) return _sharedBindings;
  _sharedBindingsAttempted = true;
  try {
    _sharedBindings = DngNativeBindings.load();
  } catch (_) {
    _sharedBindings = null;
  }
  return _sharedBindings;
}

/// Converts planar yuv420 at [srcAddress] into RGBA8 at [dstAddress].
///
/// THE SINGLE UPCONVERT IMPLEMENTATION IS NATIVE (SR-11, T13). This is a
/// binding, not an implementation: Dart must never open-code the colour
/// maths, because two implementations of one conversion eventually disagree
/// and the disagreement shows up as a subtly wrong image, not as an error.
///
/// Throws [CeyxFormatUnsupportedException] when no library loads or the
/// library was built with DNG_ENABLE_GENERIC_RAW=OFF (which drops the
/// converter) — R-J's hard failure. A missing converter cannot be worked
/// around in Dart, so returning silently (or falling back) is forbidden.
/// Throws [ArgumentError] when the native entry rejects the arguments (a
/// destination smaller than `w*h*4`, a null pointer, a non-positive extent).
void ceyxYuv420ToRgba8({
  required int srcAddress,
  required int srcCapacity,
  required int dstAddress,
  required int dstCapacity,
  required int width,
  required int height,
}) {
  final bindings = _resolveSharedBindings();
  final convert = bindings?.ceyxYuv420ToRgba8;
  if (convert == null) {
    throw CeyxFormatUnsupportedException(
      format: CeyxOutputFormat.yuv420,
      missingSymbol: 'ceyx_yuv420_to_rgba8',
      libraryPath: bindings?.loadedLibraryPath ?? kCeyxNoLibraryLoaded,
    );
  }
  final rc = convert(
    ffi.Pointer<ffi.Uint8>.fromAddress(srcAddress),
    srcCapacity,
    ffi.Pointer<ffi.Uint8>.fromAddress(dstAddress),
    dstCapacity,
    width,
    height,
  );
  if (rc != 0) {
    throw ArgumentError(
      'ceyx_yuv420_to_rgba8 rejected the request (rc=$rc) for '
      '${width}x$height: dstCapacity=$dstCapacity, srcCapacity=$srcCapacity',
    );
  }
}
