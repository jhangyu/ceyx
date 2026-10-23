import 'dart:ffi' as ffi;
import 'dart:io';

import 'package:ffi/ffi.dart';
import 'package:meta/meta.dart';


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

// VkPipelineCache persistence (Android/Vulkan only; native returns -1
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

// Native decode-slot configuration.
typedef DngDecodeConfigureSlotsNative = ffi.Int32 Function(ffi.Int32 requested);
typedef DngDecodeConfigureSlotsDart = int Function(int requested);

typedef DngDecodeConfiguredSlotsNative = ffi.Int32 Function();
typedef DngDecodeConfiguredSlotsDart = int Function();

typedef DngDecodeRecommendedSlotsNative = ffi.Int32 Function(ffi.Int64 pixels);
typedef DngDecodeRecommendedSlotsDart = int Function(int pixels);

typedef DngDecodeRecommendationClassPixelsNative =
    ffi.Int64 Function(ffi.Int32 index);
typedef DngDecodeRecommendationClassPixelsDart = int Function(int index);

// ONE format-agnostic probe/decode-into pair.
// Signatures are FROZEN; the native half is written against the same text.
//
// One pair, not two: the entries live in an ALWAYS-COMPILED translation unit
// (`native/src/ffi/ceyx_decode_into_ffi.cpp`), so both symbols exist in every
// build. A failed probe returns a negative code instead of a missing symbol.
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

// Page-aligned allocator pair backing
// CeyxNativeBufferPool's POOLED allocations (native/include/ceyx_decode_into.h
// has the full contract).
typedef CeyxPoolAlignedAllocNative =
    ffi.Pointer<ffi.Uint8> Function(ffi.Size byteCount);
typedef CeyxPoolAlignedAllocDart =
    ffi.Pointer<ffi.Uint8> Function(int byteCount);

typedef CeyxPoolAlignedFreeNative =
    ffi.Void Function(ffi.Pointer<ffi.Uint8> pointer);
typedef CeyxPoolAlignedFreeDart =
    void Function(ffi.Pointer<ffi.Uint8> pointer);

// THE ONE NATIVE IDLE FUNNEL. A quiescent host asks the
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

/// `void ceyx_native_release_gpu(void)`: TERMINAL release of the native
/// GPU context at process exit. Called once, at decode quiescence, as the last
/// ceyx call; a no-op without a GPU context. See `CeyxGpuShutdown`.
typedef CeyxNativeReleaseGpuNative = ffi.Void Function();
typedef CeyxNativeReleaseGpuDart = void Function();

// Total physical RAM, 0 when unreadable.
typedef CeyxPhysicalMemoryBytesNative = ffi.Int64 Function();
typedef CeyxPhysicalMemoryBytesDart = int Function();

// GPU device preference (0 = prefer integrated, 1 = prefer discrete); returns
// 0 applied, -1 device already selected, -2 unknown value.
typedef CeyxGpuSetDevicePreferenceNative = ffi.Int32 Function(ffi.Int32 preference);
typedef CeyxGpuSetDevicePreferenceDart = int Function(int preference);

// The FORMAT-TAKING siblings of the three format-agnostic decode-into
// entries, frozen in native/include/raw_ffi_api.h. The originals are
// UNCHANGED and remain rgba8, so this block is additive:
// format selection is a host-side choice of WHICH ENTRY to call.
//
// `out_planes` (CeyxYuv420PlaneDescriptor*) may be NULL, and Dart always
// passes null: the plane layout is fixed by contract (single contiguous
// allocation, plane order Y/Cb/Cr, tightly packed, chroma ceil(w/2) x
// ceil(h/2)), so there is nothing for Dart to learn from the descriptor that
// ceyxOutputFormatByteCount does not already state. Typed as Pointer<Void>
// for the same reason — mirroring the struct would create a second source of
// truth for a shape nobody reads.
// Failure causes, as returned by the native probe: an unrecognized file
// (the route sniff fails), a metadata-probe failure (the DNG or LibRaw
// metadata read fails, kCeyxErrProbeFailed when no finer code exists), and an
// output format the library does not know (kCeyxErrFormatUnsupportedInBuild,
// -302).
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

// The SINGLE yuv420 -> RGBA8 upconvert implementation. Dart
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
  late final DngDecodeRecommendedSlotsDart _dngDecodeEffectiveSlots;
  late final DngDecodeRecommendationClassPixelsDart
  _dngDecodeRecommendationClassPixels;

  /// Metadata-only output-extent probe. Format-agnostic: the native
  /// side routes DNG vs generic-RAW internally.
  late final CeyxProbeOutputSizeDart ceyxProbeOutputSize;

  /// Decode-into-caller-buffer entry. Format-agnostic, as above.
  late final CeyxDecodeIntoBufferDart ceyxDecodeIntoBuffer;

  /// Native-rotation `ceyx_decode_into_buffer_oriented` entry.
  late final CeyxDecodeIntoBufferOrientedDart ceyxDecodeIntoBufferOriented;

  /// Page-aligned pool allocator and its matching free
  /// (see native/include/ceyx_decode_into.h).
  late final CeyxPoolAlignedAllocDart ceyxPoolAlignedAlloc;
  late final CeyxPoolAlignedFreeDart ceyxPoolAlignedFree;

  /// Arena idle-release funnel (`ceyx_native_idle_shrink`).
  late final CeyxNativeIdleShrinkDart ceyxNativeIdleShrink;

  /// Terminal exit-time GPU release (`ceyx_native_release_gpu`).
  late final CeyxNativeReleaseGpuDart ceyxNativeReleaseGpu;

  /// `ceyx_physical_memory_bytes`: total physical RAM, 0 when unreadable.
  late final CeyxPhysicalMemoryBytesDart ceyxPhysicalMemoryBytes;

  /// `ceyx_gpu_set_device_preference`: integrated vs discrete GPU choice.
  late final CeyxGpuSetDevicePreferenceDart ceyxGpuSetDevicePreference;

  // --- the yuv420 arm ------------------------------------------

  /// Format-aware probe.
  late final CeyxProbeOutputSizeFormatDart ceyxProbeOutputSizeFormat;

  /// Format-aware decode-into entry.
  late final CeyxDecodeIntoBufferFormatDart ceyxDecodeIntoBufferFormat;

  /// Format-aware oriented decode-into entry.
  late final CeyxDecodeIntoBufferOrientedFormatDart
  ceyxDecodeIntoBufferOrientedFormat;

  /// The single native yuv420 -> RGBA8 upconvert.
  late final CeyxYuv420ToRgba8Dart ceyxYuv420ToRgba8;

  late final DngDecoderWarmupForSizeDart dngDecoderWarmupForSize;
  // Pipeline cache persistence controls.
  late final DngDecoderSetPipelineCachePathDart dngDecoderSetPipelineCachePath;
  late final DngDecoderPipelineCacheStatusDart dngDecoderPipelineCacheStatus;
  late final DngFreeResultDart dngFreeResult;

  late final DngExtractPreviewJpegDart extractPreviewJpeg;
  late final DngFreeBufferDart freeBuffer;

  /// The slot count the native layer is currently configured for.
  int configuredSlots() => _dngDecodeConfiguredSlots();

  /// ADVISORY (ruling r-6): slots this machine is recommended to run for a
  /// frame of [pixels]; pass 0 for the default 61 MP sizing frame. Nothing
  /// clamps against this — it is for display only.
  int recommendedSlotsForPixels(int pixels) =>
      _dngDecodeRecommendedSlots(pixels);

  /// Slots that actually run at once for a frame of [pixels]: the configured
  /// count limited by free device memory. Display only; pass 0 for 61 MP.
  int effectiveSlotsForPixels(int pixels) => _dngDecodeEffectiveSlots(pixels);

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
    _dngDecodeEffectiveSlots = _lib
        .lookupFunction<
          DngDecodeRecommendedSlotsNative,
          DngDecodeRecommendedSlotsDart
        >('dng_decode_effective_slots_for_pixels');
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
    ceyxGpuSetDevicePreference = _lib
        .lookupFunction<
          CeyxGpuSetDevicePreferenceNative,
          CeyxGpuSetDevicePreferenceDart
        >('ceyx_gpu_set_device_preference');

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

    ceyxYuv420ToRgba8 = _lib
        .lookupFunction<CeyxYuv420ToRgba8Native, CeyxYuv420ToRgba8Dart>(
          'ceyx_yuv420_to_rgba8',
        );

    dngDecoderWarmupForSize = _lib
        .lookupFunction<
          DngDecoderWarmupForSizeNative,
          DngDecoderWarmupForSizeDart
        >('dng_decoder_warmup_for_size');

    // Pipeline cache persistence controls.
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
  /// Logs the successfully loaded path to stderr for diagnostics.
  ///
  /// The previous version kept only the LAST candidate's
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
        // Log the loaded path so dylib provenance is traceable.
        // Print the RESOLVED absolute path, not the candidate string —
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

  /// Any symbol belonging to the library identifies its image. Held in a
  /// constant rather than a literal at the call site, so the export-manifest
  /// scanner does not count this diagnostics lookup as a binding.
  static const String _imageProbeSymbol = 'dng_free_buffer';

  /// Best-effort ABSOLUTE path of the image that [lib] was actually loaded
  /// from, for logging only.
  ///
  /// The candidate string is not good enough. The first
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
      final probe = lib.lookup<ffi.Void>(_imageProbeSymbol);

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
      final probe = lib.lookup<ffi.Void>(_imageProbeSymbol);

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
      final pathLength =
          getModuleFileNameW(hModule.value, buffer, bufferLength);
      if (pathLength == 0) return null;
      return String.fromCharCodes(buffer.asTypedList(pathLength));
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
  /// The former candidate 5, a pair of absolute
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
    // native/ sits at the repo root, so the repo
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

// --- the single upconvert binding -----------------------

/// Process-wide bindings for the top-level [ceyxYuv420ToRgba8], loaded on
/// first use.
DngNativeBindings? _sharedBindings;

/// Test-only override for the resolution above.
@visibleForTesting
DngNativeBindings? debugSharedBindingsOverride;

/// Converts planar yuv420 at [srcAddress] into RGBA8 at [dstAddress].
///
/// THE SINGLE UPCONVERT IMPLEMENTATION IS NATIVE. This is a
/// binding, not an implementation: Dart must never open-code the colour
/// maths, because two implementations of one conversion eventually disagree
/// and the disagreement shows up as a subtly wrong image, not as an error.
///
/// Throws the library-load error when no native library can be opened.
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
  final bindings = debugSharedBindingsOverride ??
      (_sharedBindings ??= DngNativeBindings.load());
  final rc = bindings.ceyxYuv420ToRgba8(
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
