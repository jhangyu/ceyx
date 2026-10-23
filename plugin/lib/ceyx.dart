/// DNG/RAW decoding through the bundled `dng_decoder_native` library.
///
/// This package is both the public Dart API and the Flutter FFI plugin that
/// makes the host app's build system bundle the native library:
///
/// * macOS   — CocoaPods embeds `macos/Libraries/libdng_decoder_native.dylib`
///             into `<App>.app/Contents/Frameworks/`.
/// * Android — Gradle packs `android/src/main/jniLibs/<abi>/
///             libdng_decoder_native.so` into the APK.
/// * Windows — CMake globs `windows/Libraries/*.dll` into the build output
///             directory next to the exe.
/// * Linux   — CMake globs `linux/Libraries/*.so*` and installs them
///             alongside the executable.
///
/// Host apps should depend on this package rather than on `ceyx_example`:
/// `ceyx_example` is a Flutter *app* project whose harness dependencies
/// (file_picker, path_provider) leak into any app that depends on it.
library;

export 'src/dng_decoder_service.dart'
    show
        DngImage,
        DngErrorCode,
        DngDecodeException,
        DngDecoderService,
        CeyxGpuDevicePreference,
        CeyxOrientationContractException;

// The fixed-slot native buffer pool and its explicit release entry.
// The idle-shrink policy type and its two contract constants are
// exported so a host can INSPECT or override the schedule — NOT because a host
// has to assemble one. `CeyxDecodePool` wires the default itself, which is
// what keeps the idle shrink zero-change for host apps.
export 'src/native_buffer_pool.dart'
    show
        CeyxNativeBufferPool,
        CeyxNativeBuffer,
        CeyxPoolShrinkPolicy,
        kPoolShrinkQuietWindow,
        kReclaimRequestQuietWindow,
        kPoolShrinkGrowLockout;

export 'src/decode_pool.dart'
    show
        CeyxDecodePool,
        CeyxPoolJobType,
        CeyxPoolOutcome,
        CeyxPoolWorkerEntry,
        CeyxPoolDiscardedException,
        CeyxPoolWorkerDiedException,
        CeyxPoolUnavailableException,
        // A reply that ARRIVED but could not be
        // turned into a result. Exported so a host can tell it apart from a
        // decode that genuinely failed natively.
        CeyxPoolResultLostException,
        ceyxDecodeWorkerMain,
        kMsgReady,
        kMsgUnavailable,
        kMsgResult,
        kMsgError,
        kMsgJob,
        kMsgShutdown,
        // Native decode-slot configuration wire protocol.
        kMsgConfigSlots,
        kMsgSlotsAck;

export 'src/raw_route.dart'
    show
        DecodeRoute,
        decodeRouteForPath,
        decodeExtensionOf,
        kRawExtensions,
        kSupportedDecodeExtensions;

export 'src/raw_error_codes.dart'
    show RawErrorCode, RawDecodeException;

export 'src/encode_bindings.dart' show CeyxEncodeErrorCode;

export 'src/encode_service.dart'
    show CeyxEncodeService, CeyxEncodeException;

export 'src/codec_format.dart'
    show
        CeyxImageFormat,
        CeyxOutputFormat,
        ceyxOutputFormatByteCount,
        ceyxYuv420PlaneOffsets;

// The SINGLE yuv420 -> RGBA8 upconvert binding.
export 'src/dng_bindings.dart' show ceyxYuv420ToRgba8;

// The one physical-memory source for host apps.
export 'src/system_memory.dart'
    show ceyxPhysicalMemoryBytes, debugCeyxPhysicalMemoryBytesOverride;

export 'src/still_error_codes.dart'
    show
        CeyxStillErrorCode,
        CeyxStillDecodeException,
        CeyxStillUnavailableException;

export 'src/still_decoder_service.dart'
    show CeyxStillImage, CeyxStillProbe, CeyxStillDecoderService;

// Native GPU display surfaces shown through a Flutter Texture.
export 'src/display_surface.dart'
    show
        CeyxDisplaySurface,
        CeyxDisplaySurfaceView,
        CeyxDisplaySurfaceException;
