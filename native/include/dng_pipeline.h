#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "ceyx_ffi_export.h"

class dng_host;
class dng_negative;
// The parsed DNG header of one decode (defined in dng_pipeline.cpp). The probe
// hands it out; the decode of the same file takes it back, so the header is
// parsed once per decode.
struct DngParsedHeader;
struct Stage4DeviceFrameConsumer;  // dng_render_params.h

struct DngPipelineResult {
  // Fused interleaved RGBA8 output (alpha=255). This
  // is the only Stage4 output field — RGB8 output no longer exists.
  // The buffer is ALWAYS the caller's. The library neither allocates nor
  // frees it, on any path.
  uint8_t* rgba_ptr = nullptr;
  size_t   rgba_size = 0;
  // When true, rgba_ptr points at a CALLER-OWNED buffer, which must never
  // be freed by the library. With the output pool gone there is no
  // other kind of buffer, so on every surviving decode route this is true; the
  // flag is retained because it is what the caller-binding step sets, and
  // because `rgba_ptr == dst` remains the caller's proof rather than its
  // assumption.
  //
  // This field is an INPUT to dng_pipeline_decode_to_rgb_sized, unlike every
  // other field on this struct, which is an output. That is why that function
  // carries it (and the rgba_ptr/rgba_size it describes) across its own result
  // reset instead of clearing it with the rest.
  //
  // This struct is INTERNAL: it carries no FFI static_assert and crosses no ABI
  // boundary, unlike DngResult.
  bool     rgba_caller_owned = false;
  uint32_t width = 0;
  uint32_t height = 0;
  // Filled by dng_pipeline_probe_output_size only (header facts the device
  // memory admission needs): whether the main IFD has a float32 device Stage 2
  // (float or 32-bit integer samples), its samples per pixel (1 = Bayer
  // mosaic, 3 = LinearRaw), and for a float32 Stage 2 the device buffers the
  // decode will hold (ceyx::DecodeSampleLayout, device_memory_admission.h):
  // Stage 1 extent, the allocating opcode step counts and the unrounded byte
  // length of every table buffer.
  bool stage2_is_float32 = false;
  uint32_t samples_per_pixel = 0;
  uint32_t stage1_width = 0;
  uint32_t stage1_height = 0;
  uint32_t opcode_sample_buffers = 0;
  uint32_t opcode_stage3_buffers = 0;
  std::vector<uint64_t> table_buffer_sizes;
  double decode_ms = 0.0;
  double process_ms = 0.0;
  int32_t error_code = 0;
};

// The process-scoped, checkout-style RGBA output pool and its three
// accessors are DELETED. Distinct per-decode buffers -- the property the pool
// existed to provide -- are now guaranteed by the caller supplying its own
// destination for every decode.

// Admission control accessors.
//
// dng_decode_slot_count()      — the configured N (constant after first use).
// dng_decode_in_flight_count() — decodes holding a slot right now. Read per
//                                area task by ConcurrentDngHost to divide the
//                                nested fan-out; never cached.
// dng_decode_max_in_flight_observed() — high-water of the above, for the gate
//                                that asserts the bound was never exceeded.
//
// These are internal instrumentation. (R4 item 1 note: dng_ffi_api.h is no
// longer "unchanged" — it now carries the C ABI the host uses to CONFIGURE the
// slot count. These remain the internal, C++-linkage half.)
CEYX_FFI_EXPORT size_t dng_decode_slot_count();
CEYX_FFI_EXPORT size_t dng_decode_in_flight_count();
CEYX_FFI_EXPORT size_t dng_decode_max_in_flight_observed();

// --- R4 item 1: configurable slot pool -----------------------------------

// Live reconfiguration of the slot pool (ruling r-5: grow at once, shrink by
// tightening admission and reclaiming slots as decodes finish, never
// pre-empting).
//
// Clamping is the CALLER's job. dng_ffi_api.cpp bounds the request only by the
// allocation-sanity constant, per ruling r-6 — there is deliberately no
// memory- or CPU-derived clamp anywhere on the propagation path. This applies
// whatever it is given, floored at 1.
//
// Exists as a C++-linkage bridge so the FFI translation unit never has to
// include decode_context.h, which pulls the DNG SDK.
CEYX_FFI_EXPORT void dng_decode_resize_slots(size_t n);

// Contexts physically allocated right now. Equals dng_decode_slot_count()
// except inside a narrowing window, where surplus contexts are still checked
// out and therefore not yet destroyable. Exposed so a gate can prove the pool
// actually shed contexts rather than only tightening its admission predicate.
CEYX_FFI_EXPORT size_t dng_decode_physical_slot_count();

// Lock-free, side-effect-free read of the configured slot count.
//
// For callers already holding their own mutex on a per-decode path — e.g. the
// Metal queue pool (dng_metal_context.cpp, inside pool_lock()). The locking
// accessor above would nest the slot-pool mutex underneath theirs AND could
// construct the entire pool as a side effect of a bookkeeping question.
CEYX_FFI_EXPORT size_t dng_decode_slot_count_relaxed();

// The same bound observed from OUTSIDE the pool's
// bookkeeping. dng_decode_max_in_flight_observed() reads a counter the pool
// maintains against its own free list, so it cannot exceed the slot count by
// construction — asserting on it is unfalsifiable. These two are maintained by
// the decode body itself:
//   dng_decode_body_max_in_flight() — high-water of decodes actually executing.
//   dng_decode_body_alias_events()  — times a decode found its DecodeContext
//                                     already occupied, i.e. the pool handed
//                                     one context to two callers. Must be 0.
CEYX_FFI_EXPORT size_t dng_decode_body_max_in_flight();
CEYX_FFI_EXPORT size_t dng_decode_body_alias_events();

// Stage-3 workspace exclusivity, and the coverage counter that
// makes its absence loud.
//
// WHY THIS EXISTS RATHER THAN A PIXEL COMPARE. An earlier concurrent
// pixel-compare gate was run against a deliberately SHARED process-wide
// Stage-3 workspace and came back byte-identical, i.e. green on a defect it was
// built to catch. Root cause: only
// Bayer files reach the Stage-3 workspace at all — decodeStages branches on
// isBayer — and the corpus held exactly ONE Bayer file, so every decode that
// could touch the shared workspace was decoding the SAME image and wrote
// byte-identical values into it. No delay setting and no repeat count could
// have made that arm go red.
//
//   dng_stage3_workspace_alias_events() — times a decode found the Stage-3
//        workspace it was handed already registered to a DIFFERENT live decode.
//        Must be 0. This detects the ALIASING ITSELF, so unlike a pixel compare
//        it does not depend on the two decodes holding different data, on the
//        race window being hit, or on the delay knob. The registry key is
//        the decode's Stage-3 device handle (dng_warp_halide.h).
//   dng_stage3_workspace_registrations() — how many decodes reached the Stage-3
//        workspace at all. A gate that asserts alias_events == 0 while this is
//        0 has asserted nothing; the gate must FAIL on zero rather than read an
//        unexercised route as a clean pass. That silent pass is the defect that
//        produced that false green.
CEYX_FFI_EXPORT size_t dng_stage3_workspace_alias_events();
CEYX_FFI_EXPORT size_t dng_stage3_workspace_registrations();

CEYX_FFI_EXPORT bool dng_pipeline_decode_to_rgb(const char *file_path,
                                   DngPipelineResult &result);

// R2 sized decode. max_dim caps the OUTPUT long edge; the aspect ratio is
// preserved by the SDK's own MaximumSize logic. max_dim <= 0 means
// full resolution and is exactly equivalent to dng_pipeline_decode_to_rgb
// (which forwards here with 0).
//
// Only the Bayer/CFA Halide path can produce a scaled result on the GPU. A
// sized request on any other path logs and falls back to full resolution
// rather than returning a cropped or failed decode.
CEYX_FFI_EXPORT bool dng_pipeline_decode_to_rgb_sized(const char *file_path,
                                         int32_t max_dim,
                                         DngPipelineResult &result);

// As dng_pipeline_decode_to_rgb_sized, but the RGBA output is
// written into the CALLER's buffer. Binds dst AFTER the internal result reset,
// which is precisely why it is a parameter and not a pre-set field on `result`:
// the reset would wipe a pre-set pointer and the decode would quietly fall back
// to the pool while the caller believed it owned the buffer.
//
// Ownership: dst is never freed by the library, on ANY exit path. This
// used to be enforced by constructing the checkout guard inactive; the guard
// and the pool it returned buffers to are both deleted, so there is no longer
// any code path that could free dst.
CEYX_FFI_EXPORT bool dng_pipeline_decode_to_rgb_into(const char *file_path, int32_t max_dim,
                                     uint8_t *dst, size_t dst_capacity,
                                     DngPipelineResult &result,
                                     // The header dng_pipeline_probe_output_size
                                     // returned for this file, consumed by the
                                     // decode. Null: the decode parses it.
                                     std::shared_ptr<DngParsedHeader> parsed_header);

// The oriented sibling of dng_pipeline_decode_to_rgb_into. exif_orientation is an
// EXPLICIT PARAMETER, not a PipelineConfig field — PipelineConfig is
// env-loaded route/settings state (loadFromEnv()), and per-call data placed
// there invites a future caller to assume it is stable and cache it.
// exif_orientation: EXIF tag values 1..8; any other value is treated as 1
// (identity), matching ceyx_orient_rgba's contract. dng_pipeline_decode_to_rgb_into
// forwards here with exif_orientation = 1, so the two entries share one body
// and can never drift.
CEYX_FFI_EXPORT bool dng_pipeline_decode_to_rgb_into_oriented(const char *file_path, int32_t max_dim,
                                              uint8_t *dst, size_t dst_capacity,
                                              int32_t exif_orientation,
                                              DngPipelineResult &result,
                                              // A CeyxOutputFormat
                                              // value (raw_ffi_api.h). 0 = rgba8,
                                              // the default, so every existing
                                              // caller is bit-identical; 1 =
                                              // planar yuv420, in which case
                                              // `dst` is ONE contiguous
                                              // allocation of
                                              // ceyx_output_format_byte_count
                                              // bytes holding the three planes
                                              // at the frozen offsets, and
                                              // dst_capacity is checked against
                                              // that same figure. This is what
                                              // retires the former DNG-route
                                              // refusal (user no-divergence
                                              // ruling): the route
                                              // is SERVED by the same Stage-4
                                              // colour body as the generic-RAW
                                              // route, not carved out of it.
                                              int32_t output_format,
                                              // Non-null: Stage4 hands the
                                              // frame to this consumer as a
                                              // device buffer (the display
                                              // surface) and dst must be
                                              // nullptr; rgba8 only
                                              // (dng_render_params.h).
                                              const Stage4DeviceFrameConsumer
                                                  *device_frame_consumer,
                                              // The header the probe of this
                                              // same file returned. Non-null:
                                              // the decode uses it and parses
                                              // nothing; consumed (the decode
                                              // fills its negative).
                                              std::shared_ptr<DngParsedHeader>
                                                  parsed_header);

// Metadata-only output-extent probe. Same sizing rules as
// dng_pipeline_decode_to_rgb_sized (the same stage4MaximumSize() +
// dng_render_stage4_output_size() pair, and the same non-Bayer downgrade of
// max_dim), without decoding: no ReadStage1Image, no Stage3, no Stage4, no
// pool acquire. Returns false on parse failure, with result.error_code set.
// On success result.width/height carry the extent and nothing else is touched.
// parsed_header, when not null, receives the parsed header on success, for
// dng_pipeline_decode_to_rgb_into_oriented of the same file.
CEYX_FFI_EXPORT bool dng_pipeline_probe_output_size(const char *file_path, int32_t max_dim,
                                    DngPipelineResult &result,
                                    std::shared_ptr<DngParsedHeader> *parsed_header);

CEYX_FFI_EXPORT bool dng_pipeline_warmup_for_size(int32_t width, int32_t height);

// Test-only: widens race windows deterministically so the concurrency gate is
// near-deterministic rather than probabilistic. DNG_RACE_DELAY_US=0 (the
// default, including unset) makes this a predictable-branch no-op. This is NOT
// removed after the migration — it stays as a permanent debugging instrument.
CEYX_FFI_EXPORT void dngRaceDelay();
