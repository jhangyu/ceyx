#include "dng_ffi_api.h"
#include "dng_error_codes.h"  // W5: unified error codes
#include <cstdlib>
#include <cstring>
#include <dng_file_stream.h>
#include <dng_host.h>
#include <dng_ifd.h>
#include <dng_info.h>
#include <dng_exceptions.h>
#include <iostream>

#include "dng_pipeline.h"
// R4 item 1: kAbsoluteMaxDecodeSlots + the advisory recommendation helpers.
#include "dng_pipeline_config.h"
// The render-parameter upload cache counters
// behind ceyx_debug_render_parameter_cache_counters below, and the declaration
// of that probe itself.
#include "raw_ffi_api.h"
#include "render_parameter_upload_cache.h"
// The persistent device arena counters behind
// ceyx_debug_persistent_device_arena_counters below.
#include "raw_persistent_device_arena.h"
// Memory-reclamation campaign M1: funnel step 3 (backend device-memory release).
#include "dng_halide_device.h"
// The user's GPU device preference (ceyx_gpu_set_device_preference).
#include "gpu_capability.h"
#include "../pipeline/device_memory_admission.h"

#include <atomic>
#include <cstdio>

#include "ceyx_ffi_export.h"
#include "heap_page_return.h"
#include "gpu_host_memory.h"

// ---------------------------------------------------------------------------
// rgb_to_rgba_neon is RETIRED. pipeline.rgba_ptr is
// unconditionally set now, so the FFI layer takes the RGBA buffer as-is.
// BOTH platforms now write RGBA8
// in-kernel (alpha=255) — the Android planar→RGBA host repack is retired.
// The ~96 MB RGBA buffer is pool-backed (checkout-style pool in
// dng_pipeline.cpp) to avoid page-faults on warm decodes.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// GPU pipeline cache persistence bridge, one contract on both GPU backends.
// Vulkan: the VkPipelineCache of the Halide Vulkan runtime fork
// (native/halide_runtime_fork/), which defines CEYX_HALIDE_VULKAN_BACKEND.
// Metal: the MTLBinaryArchive of src/pipeline/metal_pipeline_archive.cpp,
// whose backend defines CEYX_HALIDE_METAL_BACKEND.
// ---------------------------------------------------------------------------
#if defined(CEYX_HALIDE_VULKAN_BACKEND)
extern "C" {
int dng_vk_pipeline_cache_set_path(const char *path);
int dng_vk_pipeline_cache_save(void);
int dng_vk_pipeline_cache_status(void);
}
#define DNG_PIPELINE_CACHE_SET_PATH dng_vk_pipeline_cache_set_path
#define DNG_PIPELINE_CACHE_SAVE dng_vk_pipeline_cache_save
#define DNG_PIPELINE_CACHE_STATUS dng_vk_pipeline_cache_status
#elif defined(CEYX_HALIDE_METAL_BACKEND)
extern "C" {
int dng_metal_pipeline_cache_set_path(const char *path);
int dng_metal_pipeline_cache_save(void);
int dng_metal_pipeline_cache_status(void);
}
#define DNG_PIPELINE_CACHE_SET_PATH dng_metal_pipeline_cache_set_path
#define DNG_PIPELINE_CACHE_SAVE dng_metal_pipeline_cache_save
#define DNG_PIPELINE_CACHE_STATUS dng_metal_pipeline_cache_status
#endif

namespace {
// Best-effort flush; must never affect the caller's result (red line:
// cache I/O failure on any path must never fail a decode).
inline void dngAutoSavePipelineCache() {
#if defined(DNG_PIPELINE_CACHE_SAVE)
  (void)DNG_PIPELINE_CACHE_SAVE();
#endif
}
}  // namespace

namespace {
// Idle-funnel telemetry (PARITY.md clause 4). Incremented ONLY in
// ceyx_native_idle_shrink, never in a backend branch, so a run on any leg
// reports the same counters.
std::atomic<uint64_t> g_funnel_calls{0};
std::atomic<uint64_t> g_device_release_runs{0};
std::atomic<uint64_t> g_device_release_skipped_uninitialized{0};
std::atomic<uint64_t> g_device_release_errors{0};
std::atomic<uint64_t> g_page_return_calls{0};        // funnel step 4 (M4)
std::atomic<uint64_t> g_page_return_unavailable{0};  // funnel step 4 (M4)
std::atomic<uint64_t> g_last_funnel_bytes{0};
std::atomic<uint64_t> g_cold_handoff_ran{0};          // funnel step 5
std::atomic<uint64_t> g_cold_handoff_unavailable{0};  // funnel step 5
std::atomic<uint64_t> g_cold_handoff_refused{0};      // funnel step 5

const char *device_release_label(DngDeviceReleaseResult result) {
  switch (result) {
    case DngDeviceReleaseResult::kReleased: return "released";
    case DngDeviceReleaseResult::kSkippedUninitialized: return "skipped_uninitialized";
    case DngDeviceReleaseResult::kError: return "error";
  }
  return "error";
}

void count_cold_handoff(ceyx::ColdHandoff outcome) {
  switch (outcome) {
    case ceyx::ColdHandoff::ran:
      g_cold_handoff_ran.fetch_add(1, std::memory_order_relaxed);
      return;
    case ceyx::ColdHandoff::unavailable:
      g_cold_handoff_unavailable.fetch_add(1, std::memory_order_relaxed);
      return;
    case ceyx::ColdHandoff::refused:
      g_cold_handoff_refused.fetch_add(1, std::memory_order_relaxed);
      return;
  }
}

const char *cold_handoff_label(ceyx::ColdHandoff outcome) {
  switch (outcome) {
    case ceyx::ColdHandoff::ran: return "ran";
    case ceyx::ColdHandoff::unavailable: return "unavailable";
    case ceyx::ColdHandoff::refused: return "refused";
  }
  return "refused";
}
}  // namespace

extern "C" {

CEYX_FFI_EXPORT int32_t dng_decoder_set_pipeline_cache_path(const char *path) {
#if defined(DNG_PIPELINE_CACHE_SET_PATH)
  return static_cast<int32_t>(DNG_PIPELINE_CACHE_SET_PATH(path));
#else
  (void)path;
  return -1;  // unsupported on this build
#endif
}

CEYX_FFI_EXPORT int32_t dng_decoder_pipeline_cache_status(void) {
#if defined(DNG_PIPELINE_CACHE_STATUS)
  return static_cast<int32_t>(DNG_PIPELINE_CACHE_STATUS());
#else
  return -1;  // unsupported on this build
#endif
}

// The two allocating full-resolution decode entries and their shared body
// are DELETED. They were this library's only routes that allocated RGBA output.
// Callers use ceyx_decode_into_buffer (ceyx_decode_into.h), which writes into a
// buffer the caller owns.

CEYX_FFI_EXPORT int32_t dng_decoder_warmup_for_size(int32_t width, int32_t height) {
  if (width <= 0 || height <= 0) {
    return -1;
  }
  const int32_t rc = dng_pipeline_warmup_for_size(width, height) ? 0 : -2;
  // Warmup compiles all production pipelines — persist them so the
  // NEXT launch skips compilation. Save failure never fails the warmup.
  dngAutoSavePipelineCache();
  return rc;
}

CEYX_FFI_EXPORT int dng_extract_preview_jpeg(const char *filePath, uint8_t **outBuffer,
                                      int *outSize) {
  if (!filePath || !outBuffer || !outSize)
    return 5; // INVALID_ARGUMENT

  try {
    dng_host host;
    dng_file_stream stream(filePath);
    dng_info info;
    info.Parse(host, stream);
    info.PostParse(host);

    int bestPreviewIfd = -1;
    uint32 bestPreviewWidth = 0;
    for (uint32 i = 0; i < info.fIFDCount; ++i) {
      const dng_ifd &ifd = *info.fIFD[i];
      if (ifd.fCompression == 7 && ifd.fPhotometricInterpretation == 6 &&
          ifd.fNewSubFileType == 1 && ifd.fImageWidth > bestPreviewWidth) {
        bestPreviewWidth = ifd.fImageWidth;
        bestPreviewIfd = static_cast<int>(i);
      }
    }

    if (bestPreviewIfd < 0)
      return 1;

    const dng_ifd &ifd = *info.fIFD[bestPreviewIfd];
    const uint64 offset = ifd.fTileOffset[0];
    const uint32 byteCount = ifd.fTileByteCount[0];
    if (byteCount == 0)
      return 1;

    *outSize = static_cast<int>(byteCount);
    *outBuffer = new uint8_t[*outSize];
    stream.SetReadPosition(offset);
    stream.Get(*outBuffer, byteCount);
    return 0;
  } catch (const dng_exception &e) {
    return e.ErrorCode();
  } catch (...) {
    return -100;
  }
}

CEYX_FFI_EXPORT void dng_free_buffer(uint8_t *buffer) {
  if (buffer)
    delete[] buffer;
}

CEYX_FFI_EXPORT void dng_free_result(DngResult *result) {
  if (!result)
    return;
  // Frees ONLY the struct. It deliberately does NOT touch rgba_data.
  //
  // This is not an omission, it is the ownership rule. With every allocating
  // decode entry deleted, result->rgba_data is ALWAYS a pointer the CALLER
  // supplied to ceyx_decode_into_buffer, so the library must never free it.
  // The previous body released it into the RGBA output pool, which -- once
  // every caller supplies its own buffer -- meant handing a caller-owned
  // address to the pool's free list on every call. The pool's "absorb unknown
  // pointers and log" arm hid that, so it never surfaced as a failure.
  //
  // Turning that arm into free()/delete[] instead of removing it would have
  // been strictly worse: callers pass the data() of a live std::vector or a
  // Dart-owned allocation, so it would be heap corruption rather than a silent
  // no-op. Removing the arm makes every call site correct by construction
  // rather than correct only if it remembered to null the field first.
  std::free(result);
}

// The standalone RGBA free entry and the native pool's checked-out gauge
// are DELETED with the pool they served. The process-wide "nothing leaked"
// gauge they backed is now CeyxNativeBufferPool.debugTotalLiveAddresses on the
// Dart side, which counts live addresses across every isolate -- strictly more
// reach than the native counter had (user ruling OQ-4 / plan O10).

// ---------------------------------------------------------------------------
// R4 item 1 — three-layer parallelism sync (rulings r-1, r-5, r-6).
//
// The host's user setting is the single source of truth for decode
// parallelism; these entries are how it reaches the native layer.
//
// NOTE THE CLAMP, AND ESPECIALLY WHAT IS ABSENT FROM IT. The request is
// bounded by [1, kAbsoluteMaxDecodeSlots] and by NOTHING ELSE. Ruling r-6
// forbids any memory- or CPU-derived limit on the user's value, so there is
// deliberately no min() against the machine's recommended width here — and
// the recommendation entries below are consulted by nothing in this file.
// They exist so the host can DISPLAY guidance. If a future change
// reintroduces such a clamp, test_slot_config group (e) is what fails.
// ---------------------------------------------------------------------------

CEYX_FFI_EXPORT int32_t dng_decode_configure_slots(int32_t requested) {
  const size_t kMax = PipelineConfig::kAbsoluteMaxDecodeSlots;
  size_t want = requested < 1 ? size_t{1} : static_cast<size_t>(requested);
  if (want > kMax) want = kMax;
  dng_decode_resize_slots(want);
  return static_cast<int32_t>(want);
}

CEYX_FFI_EXPORT int32_t dng_decode_configured_slots(void) {
  return static_cast<int32_t>(dng_decode_slot_count());
}

// ADVISORY ONLY. pixels <= 0 means "use the 61 MP default sizing frame".
CEYX_FFI_EXPORT int32_t dng_decode_recommended_slots_for_pixels(int64_t pixels) {
  const size_t px = pixels <= 0
                        ? PipelineConfig::kDecodeDefaultSizingPixels
                        : static_cast<size_t>(pixels);
  return static_cast<int32_t>(
      PipelineConfig::decodeRecommendedSlotsForPixels(px));
}

// min(configured slots, max(1, device memory budget / decode footprint)).
// Display only: the configured value above is never clamped by it.
CEYX_FFI_EXPORT int32_t dng_decode_effective_slots_for_pixels(int64_t pixels) {
  return ceyx::decode_effective_slots_for_pixels(pixels);
}

CEYX_FFI_EXPORT int32_t ceyx_gpu_set_device_preference(int32_t preference) {
  if (preference != static_cast<int32_t>(ceyx::GpuDevicePreference::kPreferIntegrated) &&
      preference != static_cast<int32_t>(ceyx::GpuDevicePreference::kPreferDiscrete)) {
    return -2;
  }
  return ceyx::set_gpu_device_preference(
      static_cast<ceyx::GpuDevicePreference>(preference));
}

CEYX_FFI_EXPORT int64_t ceyx_physical_memory_bytes(void) {
  return static_cast<int64_t>(PipelineConfig::physicalMemoryBytes());
}

CEYX_FFI_EXPORT int64_t dng_decode_recommendation_class_pixels(int32_t index) {
  switch (index) {
  case 0:
    return static_cast<int64_t>(PipelineConfig::kDecodePixels24MP);
  case 1:
    return static_cast<int64_t>(PipelineConfig::kDecodePixels61MP);
  case 2:
    return static_cast<int64_t>(PipelineConfig::kDecodePixels108MP);
  default:
    return 0;
  }
}

// ---------------------------------------------------------------------------
// Render-parameter upload cache probe.
//
// Debug/probe surface only (see the contract comment in raw_ffi_api.h): not
// Dart-visible, nothing added to DngResult. The counters are process-wide
// totals; the gate reads deltas across decodes and asserts on BOTH numbers,
// because zero uploads with zero hits means the cache never executed.
// ---------------------------------------------------------------------------

CEYX_FFI_EXPORT int32_t ceyx_debug_render_parameter_cache_counters(
    uint64_t *out_uploads_performed, uint64_t *out_cache_hits) {
  if (!out_uploads_performed && !out_cache_hits) return -1;
  if (out_uploads_performed) {
    *out_uploads_performed = ceyx::render_parameter_uploads_performed();
  }
  if (out_cache_hits) {
    *out_cache_hits = ceyx::render_parameter_cache_hits();
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Persistent device arena probe.
//
// Debug/probe surface only (see the contract comment in raw_ffi_api.h): not
// Dart-visible, nothing added to DngResult. Process-wide totals; the first-decode
// check reads the allocation-count delta, the growth count separately (a growth
// event must stay visible instead of failing that check), and the binding count as the guard against
// an allocation delta of 0 produced by an arena that never ran.
//
// Null-pointer convention: any out-pointer may be null and is
// then skipped; -1 only when all five are null.
// ---------------------------------------------------------------------------

CEYX_FFI_EXPORT int32_t ceyx_debug_persistent_device_arena_counters(
    uint64_t *out_allocation_count, uint64_t *out_growth_reallocation_count,
    uint64_t *out_binding_count, uint64_t *out_resident_device_bytes,
    uint64_t *out_live_lane_count) {
  if (!out_allocation_count && !out_growth_reallocation_count &&
      !out_binding_count && !out_resident_device_bytes &&
      !out_live_lane_count) {
    return -1;
  }
  if (out_allocation_count) {
    *out_allocation_count = ceyx::raw_persistent_device_arena_allocation_count();
  }
  if (out_growth_reallocation_count) {
    *out_growth_reallocation_count =
        ceyx::raw_persistent_device_arena_growth_reallocation_count();
  }
  if (out_binding_count) {
    *out_binding_count = ceyx::raw_persistent_device_arena_binding_count();
  }
  if (out_resident_device_bytes) {
    *out_resident_device_bytes =
        ceyx::raw_persistent_device_arena_resident_device_bytes();
  }
  if (out_live_lane_count) {
    *out_live_lane_count = static_cast<uint64_t>(
        ceyx::raw_persistent_device_arena_live_lane_count());
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Arena idle release.
//
// ceyx_native_idle_shrink is THE ONE NATIVE IDLE FUNNEL: every native
// idle-release subsystem is reached through this single export rather than
// through a mechanism of its own. A second entry point added later for some
// other subsystem would be the defect, not the feature.
//
// The full contract (floor semantics, zero floor legal, all-zeros no-op is
// success, the caller-side quiescence precondition)
// lives on the declaration in raw_ffi_api.h and, in full, on
// raw_persistent_device_arena_shrink_to_lane_floor in
// raw_persistent_device_arena.h. It is not restated here, so there is exactly
// one copy of it to keep true.
//
// Steps, in order, on every backend: 1 arena lanes, 2 DNG decode-context
// decommit, 3 backend device-memory release, 4a idle-slot page discard, 4b
// allocator page return, 5 cold-page handoff.
// ---------------------------------------------------------------------------

CEYX_FFI_EXPORT int64_t ceyx_native_idle_shrink(int32_t floor,
                                                void *const *idle_slots,
                                                const uint64_t *idle_slot_bytes,
                                                int32_t idle_slot_count) {
  g_funnel_calls.fetch_add(1, std::memory_order_relaxed);
  // A negative floor is CLAMPED, not rejected: 0 is itself a legal floor
  // meaning "release every quiescent lane", so clamping lands on a defined
  // behaviour rather than inventing an error for an input that has an obvious
  // reading.
  const size_t clamped_floor =
      floor < 0 ? size_t{0} : static_cast<size_t>(floor);

  // Step 1: arena lanes above the floor. The arena is the Metal zero-copy
  // accelerator; off Metal it never binds a region and holds nothing.
  const ceyx::RawArenaShrinkOutcome outcome =
      ceyx::raw_persistent_device_arena_shrink_to_lane_floor(clamped_floor);

  // Step 2: DNG decode contexts, INSIDE this funnel rather
  // than beside it — a second export for DNG idle release would be the
  // defect, not the feature.
  //
  // It is a no-op returning 0 when no DNG slot pool has ever been constructed,
  // and asking that question cannot construct one: a pure-RAW session must not
  // build the pool because an idle timer wanted a bookkeeping answer. The
  // predicate deliberately is NOT "configured slots != 0" — see
  // dng_decode_slot_pool_exists() in dng_pipeline.h for why that one reads 0 on
  // a process that has decoded DNGs, and would silently disable this half
  // forever while every synthetic gate stayed green.
  const size_t dng_bytes =
      dng_decode_decommit_free_slots_to_floor(clamped_floor);

  // Step 3: backend device memory. MUST follow step 2: decommit hands context
  // device buffers back to the backend pool, and this step can only return
  // blocks that are already unused.
  const DngDeviceReleaseResult device = dng_halide_release_unused_device_memory();
  switch (device) {
    case DngDeviceReleaseResult::kReleased:
      g_device_release_runs.fetch_add(1, std::memory_order_relaxed);
      break;
    case DngDeviceReleaseResult::kSkippedUninitialized:
      g_device_release_skipped_uninitialized.fetch_add(1, std::memory_order_relaxed);
      break;
    case DngDeviceReleaseResult::kError:
      g_device_release_errors.fetch_add(1, std::memory_order_relaxed);
      break;
  }

  // Step 4a: idle pooled slots named by the host pool (which proved
  // quiescence) give their resident pages back. Same call on every leg.
  size_t discarded = 0;
  if (idle_slots != nullptr && idle_slot_bytes != nullptr) {
    for (int32_t i = 0; i < idle_slot_count; ++i) {
      // Discarded contents are undefined on some OSes (DiscardVirtualMemory),
      // so the slot no longer holds known-zero yuv420 gaps.
      ceyx::gpu_host_memory_set_zero_gap_layout(idle_slots[i], 0);
      discarded += ceyx::discard_idle_pages(idle_slots[i],
                                            static_cast<size_t>(idle_slot_bytes[i]));
    }
  }

  // Step 4b (M4.1): allocator free pages. LAST, because steps 1-4a free them.
  // Same call on every leg; see heap_page_return.h.
  if (ceyx::return_free_heap_pages() == ceyx::HeapPageReturn::ran) {
    g_page_return_calls.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_page_return_unavailable.fetch_add(1, std::memory_order_relaxed);
  }

  // Step 5 (Layer B): cold live pages to the OS, content preserved. LAST: it
  // moves what the steps above did not free. Outcome counted, never a constant.
  // A debug-only env toggle skips it: the
  // Layer-A residency cases need a funnel that does not empty the working set.
  // Skipped = no OS call, no outcome counter, "skipped_debug" in the line below.
  const bool cold_skipped = ceyx::cold_handoff_skipped_for_debug();
  const ceyx::ColdHandoff cold =
      cold_skipped ? ceyx::ColdHandoff::unavailable : ceyx::handoff_cold_pages();
  if (!cold_skipped) count_cold_handoff(cold);

  // Bytes, not lanes: steps 1, 2 and 4a SUMMED, so a caller sees one number for
  // "what this idle pass handed back". Steps 3, 4b and 5 report no byte count;
  // their outcomes are in the counters and the line below.
  const int64_t total = static_cast<int64_t>(outcome.bytes_released) +
                        static_cast<int64_t>(dng_bytes) +
                        static_cast<int64_t>(discarded);
  g_last_funnel_bytes.store(static_cast<uint64_t>(total), std::memory_order_relaxed);
  std::fprintf(stderr,
               "[IdleFunnel] event=funnel floor=%zu arena_bytes=%llu dng_bytes=%zu "
               "discarded_bytes=%zu cold_handoff=%s device_release=%s\n",
               clamped_floor,
               static_cast<unsigned long long>(outcome.bytes_released), dng_bytes,
               discarded, cold_skipped ? "skipped_debug" : cold_handoff_label(cold),
               device_release_label(device));
  std::fflush(stderr);
  return total;
}

CEYX_FFI_EXPORT void ceyx_native_release_gpu(void) {
  dng_halide_release_device();
}

CEYX_FFI_EXPORT int32_t ceyx_debug_idle_funnel_counters(
    uint64_t *out_funnel_calls, uint64_t *out_device_release_runs,
    uint64_t *out_device_release_skipped_uninitialized,
    uint64_t *out_device_release_errors, uint64_t *out_page_return_calls,
    uint64_t *out_page_return_unavailable, uint64_t *out_last_funnel_bytes,
    uint64_t *out_cold_handoff_ran, uint64_t *out_cold_handoff_unavailable,
    uint64_t *out_cold_handoff_refused) {
  if (!out_funnel_calls && !out_device_release_runs &&
      !out_device_release_skipped_uninitialized && !out_device_release_errors &&
      !out_page_return_calls && !out_page_return_unavailable &&
      !out_last_funnel_bytes && !out_cold_handoff_ran &&
      !out_cold_handoff_unavailable && !out_cold_handoff_refused) {
    return -1;
  }
  if (out_cold_handoff_ran) {
    *out_cold_handoff_ran = g_cold_handoff_ran.load(std::memory_order_relaxed);
  }
  if (out_cold_handoff_unavailable) {
    *out_cold_handoff_unavailable =
        g_cold_handoff_unavailable.load(std::memory_order_relaxed);
  }
  if (out_cold_handoff_refused) {
    *out_cold_handoff_refused = g_cold_handoff_refused.load(std::memory_order_relaxed);
  }
  if (out_funnel_calls) *out_funnel_calls = g_funnel_calls.load(std::memory_order_relaxed);
  if (out_device_release_runs) {
    *out_device_release_runs = g_device_release_runs.load(std::memory_order_relaxed);
  }
  if (out_device_release_skipped_uninitialized) {
    *out_device_release_skipped_uninitialized =
        g_device_release_skipped_uninitialized.load(std::memory_order_relaxed);
  }
  if (out_device_release_errors) {
    *out_device_release_errors = g_device_release_errors.load(std::memory_order_relaxed);
  }
  if (out_page_return_calls) {
    *out_page_return_calls = g_page_return_calls.load(std::memory_order_relaxed);
  }
  if (out_page_return_unavailable) {
    *out_page_return_unavailable =
        g_page_return_unavailable.load(std::memory_order_relaxed);
  }
  if (out_last_funnel_bytes) {
    *out_last_funnel_bytes = g_last_funnel_bytes.load(std::memory_order_relaxed);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// DNG slot residency probe. Debug/probe surface only: not Dart-visible,
// nothing added to DngResult.
//
// SCOPE HONESTY (SR-6, OQ-3): these numbers describe the MECHANISM. No DNG
// corpus exists on the development host and DNG-vs-RAW additivity is untested,
// so nothing read here may be quoted as a measured DNG saving.
//
// Three out-parameters, fixed at this first release for the same ABI reason
// ceyx_debug_persistent_device_arena_counters stays at five: widening a released
// signature silently mismatches every harness already built against the
// narrower typedef.
//
// Null-pointer convention, as elsewhere in this file: any out-pointer may be
// null and is then skipped; -1 only when all three are null.
// ---------------------------------------------------------------------------

CEYX_FFI_EXPORT int32_t ceyx_debug_dng_slot_residency_counters(
    uint64_t *out_decommit_calls, uint64_t *out_contexts_decommitted,
    uint64_t *out_physical_slots) {
  if (!out_decommit_calls && !out_contexts_decommitted &&
      !out_physical_slots) {
    return -1;
  }
  // Every accessor below is itself guarded by dng_decode_slot_pool_exists()
  // and answers 0 without constructing the pool, so this probe is safe to call
  // on a pure-RAW session — including the physical-slot count, which is the one
  // a reader would most expect to force construction.
  if (out_decommit_calls) {
    *out_decommit_calls =
        static_cast<uint64_t>(dng_decode_decommit_call_count());
  }
  if (out_contexts_decommitted) {
    *out_contexts_decommitted =
        static_cast<uint64_t>(dng_decode_contexts_decommitted_count());
  }
  if (out_physical_slots) {
    *out_physical_slots =
        dng_decode_slot_pool_exists()
            ? static_cast<uint64_t>(dng_decode_physical_slot_count())
            : 0u;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Arena idle-release probe. Debug/probe surface only (see the contract
// comment in raw_ffi_api.h): not Dart-visible, nothing added to DngResult.
//
// Null-pointer convention, as above: any out-pointer may be null and is then
// skipped; -1 only when all five are null.
// ---------------------------------------------------------------------------

CEYX_FFI_EXPORT int32_t ceyx_debug_arena_shrink_counters(
    uint64_t *out_shrink_calls, uint64_t *out_lanes_released,
    uint64_t *out_lanes_refused, uint64_t *out_bytes_released,
    uint64_t *out_resident_lane_count) {
  if (!out_shrink_calls && !out_lanes_released && !out_lanes_refused &&
      !out_bytes_released && !out_resident_lane_count) {
    return -1;
  }
  if (out_shrink_calls) {
    *out_shrink_calls = ceyx::raw_persistent_device_arena_shrink_call_count();
  }
  if (out_lanes_released) {
    *out_lanes_released =
        ceyx::raw_persistent_device_arena_shrink_lanes_released();
  }
  if (out_lanes_refused) {
    *out_lanes_refused =
        ceyx::raw_persistent_device_arena_shrink_lanes_refused();
  }
  if (out_bytes_released) {
    *out_bytes_released =
        ceyx::raw_persistent_device_arena_shrink_bytes_released();
  }
  if (out_resident_lane_count) {
    // Instantaneous and derived (it walks the lane map under its lock), unlike
    // the four process-wide totals above.
    *out_resident_lane_count = static_cast<uint64_t>(
        ceyx::raw_persistent_device_arena_resident_lane_count());
  }
  return 0;
}

} // extern "C"
