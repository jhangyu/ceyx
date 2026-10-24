#ifndef RAW_PIPELINE_CONTRACT_H_
#define RAW_PIPELINE_CONTRACT_H_

/* Plain-C anti-corruption boundary between any RAW decoder frontend and the
 * shared Halide GPU pipeline.
 *
 * HARD RULE: this header must never include or name a DNG SDK, LibRaw,
 * RawSpeed or Halide type. The moment a decoder-specific pointer appears here,
 * the architecture the spec describes has been violated.
 *
 * Error values start at -201 so they can never collide with DngErrorCode
 * (0, -1..-8, -100, -101) if both ever share one int32_t field. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Version of this plain-C surface. Bumped whenever a type, field or acceptance
 * rule here changes.
 *   1 - Initial (implicit): Bayer 2x2 and X-Trans 6x6 only.
 *   2 - Linear RGB accepted as a production layout; RawGpuInput
 *       gains component_black[4].
 *   3 - RawDevelopParams gains auto_exposure_mode and
 *       auto_exposure_ev (appended at the end, no existing offset moves).
 *   4 - RawDevelopParams gains shadows (appended at the
 *       end, no existing offset moves). Default-member-initialised to 5.0f
 *       (the DNG SDK renderer's Shadows() default) so every existing
 *       aggregate-init call site (`RawDevelopParams{}`) keeps the version-3
 *       black-lift value without editing those call sites; a raw memset(0)
 *       still yields 0.0f (removes the black lift), same as any other field
 *       here.
 *   5 - RawDevelopParams gains
 *       exif_orientation (appended at the end, no existing offset moves).
 *       EXIF tag values 1..8; any other value (including 0 from memset/
 *       malloc+zero) is treated as 1 (identity), matching ceyx_orient_rgba's
 *       contract. No new FFI entry: ceyx::decodeIntoPhase3 already constructs a
 *       RawDevelopParams develop{} locally and simply sets this field before
 *       calling raw_pipeline_decode_file_into, whose signature is unchanged.
 *   6 - RawGpuInput loses the
 *       `orientation` field (the second, redundant orientation source; the
 *       single source of truth is RawDevelopParams::exif_orientation
 *       added in version 5 above). Deleted alongside it: the LibRaw adapter
 *       assignment and its flip-to-EXIF-orientation conversion helper that
 *       populated this field, and the validator's range check + diagnostic
 *       print that read it. Mid-struct removal with no reserved slot, per
 *       the ABI ruling: RawGpuInput crosses no compatibility boundary
 *       (not Dart-mirrored, not serialized; produced and consumed within
 *       this native library in the same build). */
#define kRawContractVersion 6

typedef enum RawSampleModel {
    kRawSampleModelCfa = 0,
    kRawSampleModelMonochrome = 1,
    kRawSampleModelLinearRgb = 2,
    kRawSampleModelLinearYCbCr = 3,
    kRawSampleModelLayered = 4,
    kRawSampleModelMultiFrame = 5,
    kRawSampleModelUnknown = 6
} RawSampleModel;

typedef enum RawSampleType {
    kRawSampleTypeU16 = 0,
    kRawSampleTypeF32 = 1
} RawSampleType;

typedef enum RawMemoryLayout {
    kRawMemoryLayoutPlanar = 0,
    kRawMemoryLayoutInterleaved = 1
} RawMemoryLayout;

typedef enum RawGeometry {
    kRawGeometryRectilinear = 0,
    kRawGeometryStaggered = 1,
    kRawGeometryShiftedFrames = 2
} RawGeometry;

typedef enum RawColorKey {
    kRawColorKeyRed = 0,
    kRawColorKeyGreen = 1,
    kRawColorKeyBlue = 2,
    kRawColorKeyCyan = 3,
    kRawColorKeyMagenta = 4,
    kRawColorKeyYellow = 5,
    kRawColorKeyWhite = 6,
    kRawColorKeyFujiGreen = 7,
    kRawColorKeyUnknown = 8
} RawColorKey;

/* Values are the EXIF orientation codes; 0 means "not determined". */
typedef enum RawOrientation {
    kRawOrientationUnknown = 0,
    kRawOrientationTopLeft = 1,
    kRawOrientationTopRight = 2,
    kRawOrientationBottomRight = 3,
    kRawOrientationBottomLeft = 4,
    kRawOrientationLeftTop = 5,
    kRawOrientationRightTop = 6,
    kRawOrientationRightBottom = 7,
    kRawOrientationLeftBottom = 8
} RawOrientation;

typedef enum RawDecoderBackend {
    kRawDecoderBackendUnknown = 0,
    kRawDecoderBackendDngSdk = 1,
    kRawDecoderBackendRawSpeed3 = 2,
    kRawDecoderBackendLibRawNative = 3
} RawDecoderBackend;

typedef enum RawFrontend {
    kRawFrontendUnknown = 0,
    kRawFrontendDngSdk = 1,
    kRawFrontendLibRaw = 2
} RawFrontend;

typedef enum RawGpuBackend {
    kRawGpuBackendNone = 0,
    kRawGpuBackendMetal = 1,
    kRawGpuBackendVulkan = 2
} RawGpuBackend;

typedef enum RawErrorCode {
    kRawSuccess = 0,
    kRawErrNullPath = -201,
    kRawErrProbeFailed = -202,
    kRawErrParseFailed = -203,
    kRawErrUnpackFailed = -204,
    kRawErrLayoutUnsupported = -205,
    kRawErrMetadataInvalid = -206,
    kRawErrGpuUnavailable = -207,
    kRawErrKernelFailed = -208,
    kRawErrAllocationFailed = -209,
    kRawErrSizeOverflow = -210,
    kRawErrCancelled = -211,
    /* Sized/scaled decode requested on a build with no scaled AOT (split
     * Vulkan/Android/Linux). Matches the DNG path's documented rejection
     * (AC-D1); macOS/Metal never returns this. */
    kRawErrSizedUnsupported = -212,
    /* raw_decode_into_buffer was handed a caller buffer that is null,
     * zero-length, or smaller than width*height*4 for the extent the decode
     * will actually produce. Returned with width/height FILLED IN and
     * rgba_data NULL, so a stale size prediction is a cheap, self-healing miss
     * (the caller re-acquires at the reported extent and retries) rather than
     * an overflow. Value is `lowest existing - 1`, re-read off this enum
     * immediately before it was written. */
    kRawErrDstTooSmall = -213
} RawErrorCode;

/* Read-only borrowed view. Never owns the buffer. */
typedef struct RawPlaneView {
    const void* data;
    size_t byte_size;
    uint32_t width;
    uint32_t height;
    int64_t row_stride_bytes;
    int64_t pixel_stride_bytes;
} RawPlaneView;

typedef struct RawRect {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
} RawRect;

/* DNG SDK CFA repeat ceiling (dng_sdk_limits.h). */
#define kRawMaxCfaRepeat 8
#define kRawMaxCfaPatternCount (kRawMaxCfaRepeat * kRawMaxCfaRepeat)

typedef struct RawLayoutDescriptor {
    RawSampleModel sample_model;
    RawSampleType sample_type;
    RawMemoryLayout memory_layout;
    RawGeometry geometry;
    uint32_t plane_count;
    uint32_t components_per_pixel;

    uint32_t cfa_repeat_width;
    uint32_t cfa_repeat_height;
    const RawColorKey* cfa_pattern; /* row-major; NULL for non-CFA */
    size_t cfa_pattern_count;
} RawLayoutDescriptor;

/* values[row * repeat_width + col]; 1x1 means a single scalar in values[0]. */
typedef struct RawBlackLevelPattern {
    uint32_t repeat_width;
    uint32_t repeat_height;
    float values[kRawMaxCfaPatternCount];
} RawBlackLevelPattern;

/* Row-major out_rows x in_cols, out_rows <= 3, in_cols <= 4.
 * valid == 0 means the camera matrix is absent; downstream must NOT invent
 * one. */
typedef struct RawColorTransform {
    int32_t valid;
    uint32_t out_rows;
    uint32_t in_cols;
    float m[12];
} RawColorTransform;

typedef struct RawGpuInput {
    const RawPlaneView* planes;
    size_t plane_count;
    RawLayoutDescriptor layout;

    RawRect active_area;
    RawRect default_crop;

    RawBlackLevelPattern black;
    float white_level[4];
    float as_shot_neutral[4];
    RawColorTransform camera_to_pcs;

    /* Observability only. Nothing downstream may branch on this. */
    RawDecoderBackend decoder_backend;

    /* Per-COMPONENT black level, indexed by component number (0,1,2 for R,G,B),
     * not by colour key. For non-CFA layouts (linear RGB) spatial position and
     * colour channel do not coincide, so the spatial RawBlackLevelPattern above
     * cannot express this without misdescribing the geometry.
     *
     * All-zero means "absent". Must be all-zero when
     * layout.sample_model == kRawSampleModelCfa; the validator enforces that so
     * a reader can never be misled about which black term applies.
     * Units are raw code values, the same as RawBlackLevelPattern::values.
     * Appended at the end of the struct on purpose: no existing field's offset
     * changes (contract version 2). */
    float component_black[4];
} RawGpuInput;

typedef enum RawOutputColorSpace {
    kRawOutputColorSpaceSrgb = 0
} RawOutputColorSpace;

typedef enum RawAutoExposureMode {
    kRawAutoExposureOn = 0,  /* DEFAULT: the darkness fix is on by default (decision D-9) */
    kRawAutoExposureOff = 1
} RawAutoExposureMode;

typedef struct RawDevelopParams {
    float exposure_ev;
    float tone_curve_strength;
    RawOutputColorSpace output_space;
    uint32_t max_output_long_edge; /* 0 = full resolution */

    /* Contract version 3. Appended at the end on purpose:
     * no existing field's offset changes.
     *
     * auto_exposure_mode is the one field of this struct the adapter reads as
     * INPUT (LibRawGpuInputAdapter::build() otherwise treats RawDevelopParams
     * as purely its own output) -- set it before calling build() to request
     * kRawAutoExposureOff; the adapter preserves whatever value the caller
     * supplied through its own struct reset for exactly this reason.
     *
     * auto_exposure_ev is adapter-computed OUTPUT ONLY: any caller-supplied
     * value is ignored and overwritten. It is adapter-owned, not a caller
     * knob, so it must never be copied from a caller's original
     * RawDevelopParams after adapter.build() runs (raw_gpu_pipeline.cpp's
     * caller-knob restore explicitly excludes it). */
    int32_t auto_exposure_mode;   /* RawAutoExposureMode, default kRawAutoExposureOn */
    float   auto_exposure_ev;     /* adapter-computed; caller-supplied value is ignored */

    /* Contract version 4. Appended at the end on purpose: no
     * existing field's offset changes.
     *
     * Shadows black-lift strength, matching the DNG SDK renderer's
     * dng_negative::Shadows() default (raw_render_params_builder.cpp folds it
     * into black = shadows * ShadowScale * Stage3Gain * 0.001, capped at
     * 0.99*white -- ShadowScale/Stage3Gain have no LibRaw analogue and stay
     * fixed at 1.0, see that file for the documented limitation). Range
     * [0,50]; out-of-range clamps in the builder. The default member
     * initialiser (5.0f) is what keeps `RawDevelopParams{}` at every existing
     * call site hash-identical to the pre-Task-2.3 hard-coded literal --
     * memset(0)/malloc+zero callers get 0.0f (no black lift) instead. */
    float shadows = 5.0f;

    /* Contract version 5. Appended
     * at the end on purpose: no existing field's offset changes.
     *
     * EXIF orientation 1..8 for the fused GPU orientation store-stage
     * permutation; anything else is treated as 1 (identity), matching
     * ceyx_orient_rgba. Default-member-initialised to 1 so every existing
     * aggregate-init call site (`RawDevelopParams{}`) keeps behaving as an
     * unoriented decode without editing those call sites; a raw memset(0)
     * also yields 0, which the kernel's select-chain treats as identity. */
    int32_t exif_orientation = 1;

    /* Contract version 6.
     * Appended at the end on purpose: no existing field's offset changes.
     *
     * Set by ceyx::decodeIntoPrepare (ceyx_decode_into_ffi.cpp) from the
     * CALLER'S destination pointer/capacity, before raw_pipeline_decode_
     * file_into is ever called -- true iff `dst` is page-aligned (pointer %
     * kRawDeviceArenaAlignmentBytes == 0) AND `dst_capacity` is a page
     * multiple. This is a PROBE result forwarded as input, not an output:
     * the pipeline reads it to decide whether the unified-wrapped
     * (true zero-copy) destination path is even attemptable for this call,
     * versus the unified-degraded fallback (arena dst + one final memcpy). It carries no correctness meaning by
     * itself -- an unaligned destination is a PERFORMANCE outcome, never a
     * refusal (it is a probe, never a refusal).
     *
     * Default-member-initialised to false, which is always SAFE (it is
     * exactly the unified-degraded / fallback behaviour every pre-C2 call
     * already exhibited), so every existing `RawDevelopParams{}` /
     * memset(0) call site keeps behaving byte-for-byte as before this field
     * existed. */
    bool caller_destination_is_page_aligned = false;

    /* Contract version 7. Appended at the end on purpose: no
     * existing field's offset changes.
     *
     * A CeyxOutputFormat value (raw_ffi_api.h): 0 = kCeyxOutputFormatRgba8,
     * 1 = kCeyxOutputFormatYuv420. Held as int32_t rather than as the enum so
     * this contract header keeps its current include set -- the enum crosses
     * the FFI boundary BY VALUE and its enumerators are append-only, so the
     * int is the same frozen quantity.
     *
     * This selects a FORMAT axis, never a platform one: the branch it drives
     * in Stage-4 (dng_render_halide.cpp) behaves identically on Metal and on
     * Vulkan. Default-member-initialised to 0, so every existing
     * `RawDevelopParams{}` / memset(0) call site keeps decoding rgba8
     * byte-for-byte as before this field existed. */
    int32_t output_format = 0;

    /* Contract version 8. Appended at the end on purpose: no existing field's
     * offset changes.
     *
     * Non-null: Stage4 hands the finished rgba8 frame to this consumer as a
     * GPU device buffer (the display surface, decode_into.cpp) instead of
     * writing a caller buffer; the decode entry then takes no `dst`. The type
     * is declared in dng_render_params.h. Default nullptr: every existing call
     * site decodes into its caller buffer as before. */
    const struct Stage4DeviceFrameConsumer *device_frame_consumer = nullptr;
} RawDevelopParams;

/* Every field the contract log line requires. */
typedef struct RawDecodeDiagnostics {
    RawFrontend frontend;
    RawDecoderBackend unpack_backend;
    uint32_t rawspeed_flags;
    uint32_t rawspeed_warning_bits;
    RawSampleModel sample_model;
    uint32_t cfa_repeat_width;  /* 0 means "none" */
    uint32_t cfa_repeat_height;
    RawGpuBackend gpu_backend;
    double raw_unpack_ms;
    double gpu_process_ms;
    double total_ms;
    int64_t raw_repack_bytes;
} RawDecodeDiagnostics;

static inline const char* raw_error_name(RawErrorCode code) {
    switch (code) {
        case kRawSuccess: return "kRawSuccess";
        case kRawErrNullPath: return "kRawErrNullPath";
        case kRawErrProbeFailed: return "kRawErrProbeFailed";
        case kRawErrParseFailed: return "kRawErrParseFailed";
        case kRawErrUnpackFailed: return "kRawErrUnpackFailed";
        case kRawErrLayoutUnsupported: return "kRawErrLayoutUnsupported";
        case kRawErrMetadataInvalid: return "kRawErrMetadataInvalid";
        case kRawErrGpuUnavailable: return "kRawErrGpuUnavailable";
        case kRawErrKernelFailed: return "kRawErrKernelFailed";
        case kRawErrAllocationFailed: return "kRawErrAllocationFailed";
        case kRawErrSizeOverflow: return "kRawErrSizeOverflow";
        case kRawErrCancelled: return "kRawErrCancelled";
        case kRawErrSizedUnsupported: return "kRawErrSizedUnsupported";
        default: return "kRawErrUnknown";
    }
}

/* Fixed spellings so log lines are machine-checkable. */
static inline const char* raw_backend_name(RawDecoderBackend backend) {
    switch (backend) {
        case kRawDecoderBackendDngSdk: return "dng_sdk";
        case kRawDecoderBackendRawSpeed3: return "rawspeed3";
        case kRawDecoderBackendLibRawNative: return "libraw_native";
        default: return "unknown";
    }
}

static inline const char* raw_frontend_name(RawFrontend frontend) {
    switch (frontend) {
        case kRawFrontendDngSdk: return "dng_sdk";
        case kRawFrontendLibRaw: return "libraw";
        default: return "unknown";
    }
}

static inline const char* raw_gpu_backend_name(RawGpuBackend backend) {
    switch (backend) {
        case kRawGpuBackendMetal: return "metal";
        case kRawGpuBackendVulkan: return "vulkan";
        default: return "none";
    }
}

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif  /* RAW_PIPELINE_CONTRACT_H_ */
