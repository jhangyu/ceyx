#ifndef DNG_RENDER_PARAMS_H_
#define DNG_RENDER_PARAMS_H_

// Extracted from dng_render_halide.cpp's anonymous namespace so a second
// translation unit (the LibRaw parameter builder) can reach the SHARED Stage4
// core. Nothing here is new logic: the struct body and the function signatures
// are byte-for-byte what dng_render_halide.cpp already defined.
//
// This is one shared Stage4 core, not a per-decoder copy:
// exactly two run* declarations exist below, and both frontends call them.

#include <cstdint>
#include <vector>

#include "dng_1d_table.h"
#include "dng_auto_ptr.h"
#include "dng_host.h"
#include "dng_hue_sat_map.h"
#include "dng_matrix.h"
#include "dng_negative.h"
#include "dng_render.h"

#include "dng_pipeline_config.h"
#include "ceyx_ffi_export.h"

struct halide_buffer_t;
namespace ceyx { class RawPersistentDeviceArena; }
struct ExactWarpInputs;  // dng_warp_halide.h

// Transcribed unchanged from dng_render_halide.cpp:369-407.
struct RenderParams {
    dng_vector camera_white_vec;
    dng_matrix camera_to_rgb_mat;
    dng_matrix rgb_to_final_mat;
    dng_1d_table exp_table_ref;
    dng_1d_table tone_table_ref;
    dng_1d_table gamma_table_ref;
    AutoPtr<dng_hue_sat_map> huesat_map_ref;
    AutoPtr<dng_hue_sat_map> look_map_ref;
    AutoPtr<dng_1d_table> huesat_encode_ref;
    AutoPtr<dng_1d_table> huesat_decode_ref;
    AutoPtr<dng_1d_table> look_encode_ref;
    AutoPtr<dng_1d_table> look_decode_ref;

    float camera_white[3] = {1.0f, 1.0f, 1.0f};
    float camera_to_rgb[9] = {};
    float rgb_to_final[9] = {};
    std::vector<float> exp_ramp;
    std::vector<float> tone_curve;
    std::vector<float> encode_gamma;

    std::vector<float> huesat_table;
    std::vector<float> huesat_encode;
    std::vector<float> huesat_decode;
    int32_t huesat_hue_div = 0;
    int32_t huesat_sat_div = 0;
    int32_t huesat_val_div = 0;
    int32_t huesat_has_table = 0;
    int32_t huesat_has_encoding = 0;

    std::vector<float> look_table;
    std::vector<float> look_encode;
    std::vector<float> look_decode;
    int32_t look_hue_div = 0;
    int32_t look_sat_div = 0;
    int32_t look_val_div = 0;
    int32_t look_has_table = 0;
    int32_t look_has_encoding = 0;
};

// DNG-side parameter builder (unchanged behaviour).
// Signature transcribed from dng_render_halide.cpp:768-772.
CEYX_FFI_EXPORT bool buildRenderParams(dng_host& host,
                       dng_negative& negative,
                       const dng_render& renderer,
                       const PipelineConfig& config,
                       RenderParams& params);

// Appends the byte length of each of the twelve Stage-4 parameter buffers the
// runner binds for this negative (nine packed colour tables, camera white,
// two matrices), unrounded. Builds the RenderParams to size them, so the
// sizes are the bound ones. false (stderr names it) when the negative has no
// colour spec.
CEYX_FFI_EXPORT bool dng_render_params_device_buffer_sizes(dng_host& host,
                                                           dng_negative& negative,
                                                           const dng_render& renderer,
                                                           std::vector<uint64_t>& sizes);

// Per-decode state container. Forward declaration
// only — the definition lives in src/pipeline/decode_context.h, which is not on
// every consumer's include path. A null ctx means "no decode frame" (the plain
// dng_host harness paths); see the two Stage-4 entry points below.
struct DecodeContext;

// Stage4 failure-reason channel.
//
// The two Stage4 runners below return bool, which cannot distinguish an
// overlap refusal from a kernel/copy failure. The FFI layer needs exactly that
// distinction to report -402 (kCeyxOrientErrOverlap) versus -403
// (kCeyxOrientErrKernel), so the runners publish the reason here instead of
// the caller having to guess from a bare false.
//
// STALENESS CONTRACT (tightened in fix cycle 2, review blocker B-2):
// READ THIS VALUE ONLY AFTER AN EXPLICIT dngRenderStage4ResetFailureReason()
// FOLLOWED BY THE CALL UNDER TEST. The reader must own the reset.
//
// Why the runners resetting themselves is NOT sufficient, which is exactly what
// B-2 caught: a consumer such as the FFI layer reads this after a WHOLE
// PIPELINE, not after a runner. Plenty of phase-3 failures return before any
// runner executes at all — parse failure, stage3 failure, OpcodeList2 failure,
// a dst-too-small refusal on the RAW route. On those paths no runner runs, so
// nothing resets, and a reader that trusted a bare "last reason" would pick up
// a kKernel or kOverlap left by a PREVIOUS decode on the same thread and
// overwrite the real upstream error with -403/-402. That would, among other
// things, silently destroy the dst-too-small bounded-retry contract by turning
// a recoverable size error into a kernel failure.
//
// The value is thread-local (decodes overlap under a shared_lock,
// so a plain static would let concurrent decodes clobber each other). The two
// runners additionally reset on entry, which is retained as defence in depth
// for direct runner callers — but it is NOT the contract, and no consumer may
// rely on it in place of its own reset.
//
// After a true return the value is always kNone.
//
// kNone on a false return is legitimate and means "failed for a reason that is
// not orientation-specific" (bad arguments, scratch allocation, SDK fallback
// refusal). The FFI layer must keep its existing generic error for that case
// and must not translate kNone into -402 or -403.
//
// Deliberately declared HERE and not in ceyx_orient.h: the
// orient implementation TU is not part of the shipping dylib, and this channel
// has to outlive it. It also carries no PipelineConfig dependency —
// PipelineConfig is env/route settings and this is per-call data.
enum class Stage4FailureReason : int32_t {
    kNone    = 0,
    kOverlap = 1,  // src/dst alias — FFI maps to kCeyxOrientErrOverlap (-402)
    kKernel  = 2,  // kernel or copy_to_host returned non-zero — maps to -403
};

// Clears this thread's Stage4 failure reason to kNone. Call this IMMEDIATELY
// BEFORE the operation whose failure you intend to classify — the reader owns
// the reset (see the staleness contract above). Cheap: one thread-local store.
CEYX_FFI_EXPORT void dngRenderStage4ResetFailureReason();

// Reads the current thread's Stage4 failure reason. Meaningful only when paired
// with a preceding dngRenderStage4ResetFailureReason(); without that pairing the
// value may belong to an earlier call on this thread.
CEYX_FFI_EXPORT Stage4FailureReason dngRenderStage4LastFailureReason();

// Fusion, for every 2-D CFA mosaic: the extra
// inputs a FUSED demosaic+render kernel needs beyond the Stage-4 render
// parameters. Present => a fused entry is dispatched and `stage3_device_buf`
// carries the CFA MOSAIC rather than a Stage-3 RGB16 frame. `xtrans_cfa`
// non-null selects the X-Trans kernel; null selects the Bayer kernel (which
// reads red_x/red_y). One struct for both mosaic kinds keeps every mosaic
// semantic (2-D source, crop-as-scalars, 2-D black tile, 2-D matrix shapes)
// shared by construction.
//
// WHY THE MOSAIC IS PASSED WHOLE AND THE CROP TRAVELS SEPARATELY (load-bearing
// for byte-identity): the two-stage path demosaics the FULL plane and only then
// crops the Stage-3 result, so demosaicing the last in-crop column still reads
// REAL out-of-crop pixels. Cropping the mosaic first would instead hit the CFA
// boundary wrap there, and would also shift the CFA phase. So the kernel
// receives the whole plane plus the crop origin, and clamps against the CROPPED
// extents.
struct FusedMosaicSource {
    int red_x = 0;              // Bayer CFA phase of the FULL plane (ignored when xtrans_cfa is set)
    int red_y = 0;
    const int32_t* xtrans_cfa = nullptr;   // 36 entries row-major, values {0,1,2}; non-null => X-Trans
    const float* black_values = nullptr;   // black repeat tile, row-major
    int black_width = 1;
    int black_height = 1;
    float inv_range = 1.0f;     // 65535 / (white - black_max)
    // DNG: non-null selects the Bayer kernel whose source is the demosaic frame
    // plus the exact WarpRectilinear (dng_bayer_warp_fused_render): the mosaic
    // is the Stage-2 image, already linear, so black_values/inv_range are unused.
    // dng_warp_halide.h (dng_stage3_device_warp_inputs).
    ExactWarpInputs* exact_warp = nullptr;
};

// Foveon fusion (2026-10-02): non-null selects the FUSED linear-RGB (X3F)
// kernel. The source handed to the runner is then the decoder's interleaved
// U16 RGB frame wrapped as a FLAT 1-D buffer (same shape on every backend),
// passed WHOLE; the crop travels as the crop_l/crop_t scalars and the kernel
// gathers base = (y + crop_t) * src_row_stride_elements + (x + crop_l) * 3.
// Mutually exclusive with FusedMosaicSource (both non-null => refused).
struct FusedLinearRgbSource {
    const float* black_values = nullptr;   // 3 per-component entries
    float inv_range = 1.0f;                // 65535 / (white - max component black)
    int32_t src_row_stride_elements = 0;   // decoder pitch in U16 ELEMENTS
};

// A destination that takes the finished RGBA8 frame as a GPU device buffer
// instead of host memory: the display surface (decode_into.cpp hands one to
// the routes). The runner renders into a device buffer of width x height in
// the consumer's pixel order and passes it to take_frame, which copies it on
// the GPU. Declared here and implemented by the decode layer, so the Stage4
// runner links without the display code (test executables compile the runner
// without it). rgba8 only.
struct Stage4DeviceFrameConsumer {
    int32_t width = 0;               // the ORIENTED extent the consumer accepts
    int32_t height = 0;
    int32_t output_blue_first = 0;   // 0 = RGBA bytes, non-zero = BGRA bytes
    void* context = nullptr;
    // Takes the frame: uint8, interleaved x/y/c (stride 4, width*4, 1), device
    // side current, a whole device allocation. Returns 0 when taken.
    int32_t (*take_frame)(void* context, halide_buffer_t* rgba_device_frame) = nullptr;
};

// THE shared Stage4 core, the only Stage4 runner: every route (DNG and RAW)
// hands it a device-resident (or host-backed, uploaded) source.
CEYX_FFI_EXPORT bool runRenderStage4HalideAotFromDevice(halide_buffer_t* stage3_device_buf,
                                        float src_scale,
                                        int crop_l,
                                        int crop_t,
                                        int src_w,
                                        int src_h,
                                        int dst_w,
                                        int dst_h,
                                        const RenderParams& params,
                                        uint8_t* dst,
                                        DecodeContext* ctx = nullptr,
                                        // EXIF 1..8; anything else is treated as 1.
                                        int32_t exif_orientation = 1,
                                        // The calling lane's device arena
                                        // (destination region on a discrete
                                        // device); nullptr lets Halide allocate.
                                        ceyx::RawPersistentDeviceArena* persistent_device_arena = nullptr,
                                        // Fusion: non-null selects
                                        // the FUSED kernel. Everything else on
                                        // this path -- the per-lane render
                                        // parameter cache, the destination
                                        // decision, the device
                                        // sync, the D2H copy bracket and the
                                        // failure-reason publication -- is SHARED,
                                        // not duplicated: the fused route differs
                                        // only in which AOT entry is dispatched
                                        // and which inputs it takes.
                                        // nullptr keeps every existing caller
                                        // bit-identical.
                                        const FusedMosaicSource* fused_mosaic_source =
                                            nullptr,
                                        // A CeyxOutputFormat value
                                        // (raw_ffi_api.h) -- 0 = rgba8 (today's
                                        // behaviour and the default, so every
                                        // existing caller is bit-identical),
                                        // 1 = planar yuv420.
                                        //
                                        // `dst` remains ONE contiguous caller
                                        // allocation in both formats. Under
                                        // yuv420 the runner lays three plane
                                        // views over it at the frozen offsets
                                        // (raw_ffi_api.h's layout contract) and
                                        // dispatches the yuv420 AOT entry; the
                                        // format is never an Expr inside a
                                        // kernel.
                                        //
                                        // THE BRANCH THIS PARAMETER DRIVES TURNS
                                        // ON FORMAT, NEVER ON PLATFORM: under
                                        // yuv420 the planes are never written in
                                        // place, on every backend (the wrap
                                        // entries take no offset).
                                        int32_t output_format = 0,
                                        // Foveon fusion: non-null selects the
                                        // fused linear-RGB kernel (see
                                        // FusedLinearRgbSource). nullptr keeps
                                        // every existing caller bit-identical.
                                        const FusedLinearRgbSource*
                                            fused_linear_rgb_source = nullptr,
                                        // Non-null: the frame goes to this
                                        // consumer as a device buffer instead
                                        // of into `dst`, which must then be
                                        // nullptr (Stage4DeviceFrameConsumer).
                                        const Stage4DeviceFrameConsumer*
                                            device_frame_consumer = nullptr);

// Device->host copy bracket. Written only by
// dng_render_halide.cpp's runRenderStage4HalideAotFromDevice, which is the
// sole writer. Reset to 0.0 at entry of every call to that function; set to
// the measured elapsed ms only when its copy_to_host actually runs.
// raw_gpu_pipeline.cpp reads this right after the Stage4
// call to fill out.timing.device_to_host_copy_ms.
CEYX_FFI_EXPORT double runRenderStage4LastDeviceToHostCopyMilliseconds();

// Did the LAST call to runRenderStage4HalideAotFromDevice on THIS thread have
// the kernel write the caller's own pool slot (unified device, zero copies)?
// Same thread_local + reset-at-entry discipline as the copy bracket above, and
// for the same reason: overlapping decodes on other lanes must not clobber this
// lane's reading.
// Consumed by raw_gpu_pipeline.cpp to fill
// RawTimingDiagnostics.unified_memory_path_active.
CEYX_FFI_EXPORT bool runRenderStage4LastCallerDestinationWrapWasUsed();

// RGBA8 destination-scratch accounting. The full definition
// of what is and is not counted is at the writer (dng_render_halide.cpp); the
// short form: the RGBA8-shaped destination bytes a decode materialised IN
// ADDITION to the caller's own buffer, i.e. the arena destination region or
// Halide's own device allocation for the destination.
//
// Reads 0 on the yuv420 path because that path's destination is three planes
// totalling 1.5 B/px and no RGBA8 scratch exists on it. That zero is only
// EVIDENCE because the same counter goes to a full w*h*4 on the rgba8
// arena/device path -- a counter that cannot move is not an instrument, and
// its 0 would be indistinguishable from never having been wired. Any report
// quoting a yuv420 zero must show the rgba8 nonzero from the same build.
//
// Per-decode: thread_local, reset at entry of every
// runRenderStage4HalideAotFromDevice call, same discipline as the two readings
// above. Use this to assert about ONE decode.
// High-water: process-wide and monotonic. Use this to assert that no decode in
// a whole run ever materialised a full frame.
CEYX_FFI_EXPORT uint64_t runRenderStage4LastRgbaScratchBytes();
CEYX_FFI_EXPORT uint64_t runRenderStage4RgbaScratchHighWaterBytes();

// TEST-ONLY fault injection, never called by shipping code.
// When armed, runRenderStage4HalideAotFromDevice treats an otherwise
// successful Stage4 dispatch as a kernel failure at the post-submission
// position, so a gate can observe what
// the in-place destination error path does while a committed command buffer
// is still writing the caller's pool slot. Process-wide, not thread_local: the gate
// arms once and then drives concurrent lanes.
//
// extern "C" so drivers can declare it locally without dragging this header's
// Adobe DNG SDK dependencies into a test translation unit; `int` rather than
// `bool` for the same ABI-stability reason.
extern "C" CEYX_FFI_EXPORT void dngRenderStage4SetKernelFailureInjectionArmed(int armed);
extern "C" CEYX_FFI_EXPORT int dngRenderStage4KernelFailureInjectionIsArmed();

// Needed by the LibRaw builder so "identity" is explicit, never uninitialised.
// Signatures transcribed from dng_render_halide.cpp. Note all four ints are
// by reference; the helper itself sets the
// divisions to 2/2/2 and has_table to 0.
CEYX_FFI_EXPORT void toIdentityHueSatMap(std::vector<float>& table,
                         int32_t& hue_div,
                         int32_t& sat_div,
                         int32_t& val_div,
                         int32_t& has_table);
CEYX_FFI_EXPORT void toIdentityCurve(std::vector<float>& table);

#endif  // DNG_RENDER_PARAMS_H_
