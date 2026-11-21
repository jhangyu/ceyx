#include "dng_pipeline.h"

#include "process_environment.h"
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <memory>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <dng_color_space.h>
#include <dng_simple_image.h>
#include <dng_exceptions.h>
#include <dng_file_stream.h>
#include <dng_host.h>
#include <dng_ifd.h>
#include <dng_image.h>
#include <dng_info.h>
#include <dng_lens_correction.h>
#include <dng_mosaic_info.h>
#include <dng_negative.h>
#include <dng_opcodes.h>
#include <dng_tag_values.h>
#include <dng_pixel_buffer.h>
#include <dng_render.h>

// THE output-format sizing oracle, the same header the FFI capacity
// refusal and the Stage-4 runners use. The DNG route's own capacity checks go
// through it so one formula governs every destination on both routes.
#include "ceyx_output_format_size.h"
#include "concurrent_dng_host.h"
#include "decode_context.h"
#include "device_source_upload.h"
#include "dng_cfa_phase.h"
#include "dng_error_codes.h"  // W5: unified DngErrorCode enum
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_harness.h"
#include "dng_opcodelist2_halide.h"
#include "dng_render_halide.h"
#include "dng_render_params.h"
#include "dng_warp_halide.h"
#include "dng_halide_device.h"
#include "gpu_host_memory.h"
#include "raw_persistent_device_arena.h"
#if defined(CEYX_HALIDE_METAL_BACKEND)
#include "dng_metal_context.h"
#endif

namespace {

using Clock = std::chrono::high_resolution_clock;

// L-11: runtime gate for pipeline informational/diagnostic stderr banners.
// Follows the DNG_STAGE1_TIMING / DNG_MAP_POLY_TIMING lazy-cache pattern
// (DiagnosticConfig category in dng_pipeline_config.h).
bool pipelineVerbose() {
  static const bool cached = []() {
    const std::optional<std::string> v_value = ceyx::process_environment_variable("DNG_PIPELINE_VERBOSE");
    const char *v = v_value ? v_value->c_str() : nullptr;
    return v && v[0] != '0';
  }();
  return cached;
}

bool requireGpuBackend(const char *path) {
  if (dng_halide_gpu_available()) {
    return true;
  }
  fprintf(stderr, "[Pipeline] GPU capability gate FAILED for %s: "
          "backend=%s; decode requires Metal (macOS) or Vulkan (Android, "
          "Windows, Linux). On Linux this usually means a missing Vulkan ICD "
          "(install libvulkan1 plus a driver such as mesa-vulkan-drivers). "
          "No SDK-CPU fallback route available.\n",
          path, dng_halide_gpu_backend_name());
  return false;
}

// Reads the Bayer CFA phase out of the parsed DNG metadata (see
// dng_cfa_phase.h for the mapping and why ActiveArea needs no correction).
// Returns false (Stage 3 fails, kDngErrStage3Failed) when the phase cannot be
// determined: the Bayer kernels only know 2x2 patterns with a red site, and a
// guessed phase would produce wrong colours with no error.
bool resolveCfaPhase(const dng_negative &negative, int &red_x, int &red_y) {
  const char *reason = nullptr;
  if (dng_resolve_cfa_phase(negative, red_x, red_y, &reason)) {
    return true;
  }
  fprintf(stderr,
          "[Pipeline] Stage3 refused: CFA phase undetermined (%s); expected a "
          "2x2 CFAPattern with one red site\n",
          reason ? reason : "unknown");
  return false;
}

bool copyImageToInterleaved16(const dng_image *image, std::vector<uint16_t> &out,
                              uint32_t &width, uint32_t &height,
                              uint32_t &planes) {
  if (!image)
    return false;
  width = image->Width();
  height = image->Height();
  planes = image->Planes();
  if (width == 0 || height == 0 || planes == 0 || image->PixelType() != ttShort)
    return false;

  out.resize(static_cast<size_t>(width) * height * planes);
  dng_pixel_buffer buffer;
  buffer.fArea = image->Bounds();
  buffer.fPlane = 0;
  buffer.fPlanes = planes;
  buffer.fPixelType = ttShort;
  buffer.fPixelSize = sizeof(uint16_t);
  buffer.fData = out.data();
  buffer.fRowStep = static_cast<int32>(width * planes);
  buffer.fColStep = static_cast<int32>(planes);
  buffer.fPlaneStep = 1;
  const_cast<dng_image *>(image)->Get(buffer);
  return true;
}

AutoPtr<dng_image> allocStage3Image(dng_host &host, uint32_t width,
                                    uint32_t height, uint32_t planes) {
  dng_point size(static_cast<int32>(height), static_cast<int32>(width));
  return AutoPtr<dng_image>(
      host.Make_dng_image(dng_rect(size), planes, ttShort));
}

// The checkout-style RGBA output pool that lived here is DELETED, along
// with its acquire/release/checked_out_count accessors and the three C-linkage
// bridges that exported them. Every full-resolution RGBA output address in the
// process is now owned by a CeyxNativeBufferPool on a Dart isolate and reaches
// this pipeline as a caller-supplied destination.

}  // namespace (reopened below)

// Mutex rework, re-derived for the host-configured lane width. N contexts,
// constructed at first use and RESIZABLE thereafter: the host's configured
// lane width arrives through dng_decode_configure_slots() and is applied
// immediately (grow at once, shrink as in-flight decodes finish). The old policy clamp at 4 is gone, and there is no memory-derived
// clamp in its place — PipelineConfig::decodeRecommendedSlots() is ADVISORY
// and is displayed by the host, never enforced here.
//
// PipelineConfig::decodeSlotCount() supplies only the pre-configuration
// default.
// "Has the slot pool actually been constructed?", recorded at
// the single place construction can happen (decodeSlotPool() below).
//
// WHY NOT g_configured_slots: that atomic is written by
// only TWO of decodeSlotPool()'s callers — dng_decode_resize_slots and
// dng_decode_slot_count — while the DECODE PATH ITSELF constructs the pool
// without ever writing it (decodeSlotPool().acquire() in the decode entry points). A
// process that has decoded DNGs, i.e. exactly the state whose pages the idle release exists
// to reclaim, can therefore still read g_configured_slots == 0. Guarding the
// idle funnel on it would skip the DNG half forever while every synthetic test
// stayed green, because those tests construct their own DecodeSlotPool and
// never consult this global. Recording construction at the construction site
// is the predicate that cannot drift from the thing it claims to describe.
static std::atomic<bool> g_slot_pool_constructed{false};

DecodeSlotPool &decodeSlotPool() {
  // DELIBERATELY LEAKED. A by-value function-local static
  // would run N Metal device_free calls (stage2_device_dst) during static
  // destruction, ordered only by static-destruction rules relative to the
  // Halide/Metal runtime's own teardown. That exit path did not exist while
  // contexts were stack-scoped per decode, and no gate covers it for the
  // dylib-inside-a-host-app case. Nothing observable depends on running these
  // destructors: the OS reclaims the mapping and the device at process exit.
  static DecodeSlotPool *pool = [] {
    auto *p = new DecodeSlotPool(PipelineConfig::decodeSlotCount());
    g_slot_pool_constructed.store(true, std::memory_order_release);
    return p;
  }();
  return *pool;
}

// Answers the idle funnel's "is there a DNG slot pool at all?"
// WITHOUT constructing one — which is the entire point, since touching the
// accessor above would build the pool on a pure-RAW session just to answer a
// bookkeeping question.
bool dng_decode_slot_pool_exists() {
  return g_slot_pool_constructed.load(std::memory_order_acquire);
}

// Decode-body occupancy census, deliberately INDEPENDENT of
// the pool's own counters. `DecodeSlotPool::in_flight_` can never exceed the
// slot count — that is an invariant of the data structure, so asserting it
// cannot fail. These counters are maintained by the decode itself, so a pool
// that aliased one context to two callers, or that over-issued slots, shows up
// here as a high-water above N or a non-zero alias count.
std::atomic<int> &decodeBodyLive() {
  static std::atomic<int> live{0};
  return live;
}
std::atomic<int> &decodeBodyHighWater() {
  static std::atomic<int> high{0};
  return high;
}
std::atomic<int> &decodeBodyAliasEvents() {
  static std::atomic<int> alias{0};
  return alias;
}

class DecodeBodyCensus {
 public:
  explicit DecodeBodyCensus(DecodeContext &ctx) : ctx_(ctx) {
    // An already-occupied context means two decodes hold the SAME
    // DecodeContext — the failure the slot bound exists to prevent, and the
    // one the pool's own accounting structurally cannot see.
    if (ctx_.body_occupied.exchange(true, std::memory_order_acq_rel)) {
      decodeBodyAliasEvents().fetch_add(1, std::memory_order_relaxed);
    }
    const int now = decodeBodyLive().fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev = decodeBodyHighWater().load(std::memory_order_relaxed);
    while (now > prev && !decodeBodyHighWater().compare_exchange_weak(
                             prev, now, std::memory_order_relaxed)) {
    }
  }
  ~DecodeBodyCensus() {
    decodeBodyLive().fetch_sub(1, std::memory_order_acq_rel);
    ctx_.body_occupied.store(false, std::memory_order_release);
  }
  DecodeBodyCensus(const DecodeBodyCensus &) = delete;
  DecodeBodyCensus &operator=(const DecodeBodyCensus &) = delete;

 private:
  DecodeContext &ctx_;
};

size_t dng_decode_body_max_in_flight() {
  const int v = decodeBodyHighWater().load(std::memory_order_relaxed);
  return v < 0 ? 0 : static_cast<size_t>(v);
}
size_t dng_decode_body_alias_events() {
  const int v = decodeBodyAliasEvents().load(std::memory_order_relaxed);
  return v < 0 ? 0 : static_cast<size_t>(v);
}

// Stage-3 exclusivity registry.
//
// Two decodes must never hold the same Stage-3 at the same time. The
// concurrent pixel-compare gate cannot see that violation unless the two
// decodes happen to hold DIFFERENT data and the race window is actually hit —
// on 2026-09-03 neither was true and a fully shared workspace produced
// byte-identical output. This detects
// the aliasing directly, so it is independent of corpus, timing and delay.
//
// The key is the decode's Stage-3 device handle (dng_warp_halide.h), which
// owns that decode's Stage-3 device allocation for the handle's whole life.
// Ownership, not just presence, is recorded: a second acquisition by the SAME
// owner is refcounted and is not an alias event. Only a second, DIFFERENT
// owner is.
class Stage3WorkspaceRegistry {
 public:
  // Returns true if this call took ownership (and must therefore release).
  // Returns false when the pointer is already owned by another live decode —
  // that is the alias event; the caller must NOT release someone else's entry.
  bool acquire(const void *ptr, const void *owner) {
    if (!ptr) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    ++registrations_;
    auto it = live_.find(ptr);
    if (it == live_.end()) {
      live_.emplace(ptr, Entry{owner, 1});
      return true;
    }
    if (it->second.owner == owner) {
      ++it->second.depth;  // legitimate nested acquisition within one decode
      return true;
    }
    ++alias_events_;
    return false;
  }

  void release(const void *ptr) {
    if (!ptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = live_.find(ptr);
    if (it == live_.end()) return;
    if (--it->second.depth <= 0) live_.erase(it);
  }

  size_t alias_events() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return alias_events_;
  }
  size_t registrations() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return registrations_;
  }

 private:
  struct Entry {
    const void *owner;
    int depth;
  };
  mutable std::mutex mutex_;
  std::map<const void *, Entry> live_;
  size_t alias_events_ = 0;
  size_t registrations_ = 0;
};

Stage3WorkspaceRegistry &stage3WorkspaceRegistry() {
  static Stage3WorkspaceRegistry r;
  return r;
}

// RAII scope covering the whole live range of one decode's Stage-3:
// constructed as soon as the handle is dispatched, destroyed when the last
// consumer of those pixels has finished.
class ScopedStage3Workspace {
 public:
  ScopedStage3Workspace(const void *ptr, const void *owner) : ptr_(ptr) {
    owned_ = stage3WorkspaceRegistry().acquire(ptr_, owner);
  }
  ~ScopedStage3Workspace() {
    if (owned_) stage3WorkspaceRegistry().release(ptr_);
  }
  ScopedStage3Workspace(const ScopedStage3Workspace &) = delete;
  ScopedStage3Workspace &operator=(const ScopedStage3Workspace &) = delete;

 private:
  const void *ptr_;
  bool owned_ = false;
};

// Owner token for the registry. The DecodeContext is the per-decode identity
// (one context per in-flight decode, enforced by DecodeBodyCensus above), so it
// is the correct key. Plain-host callers have no context; the dng_host is then
// per-decode by construction and serves as the token.
const void *stage3WorkspaceOwner(dng_host &host) {
  const void *ctx = dng_decode_context_for(host);
  return ctx ? ctx : static_cast<const void *>(&host);
}

size_t dng_stage3_workspace_alias_events() {
  return stage3WorkspaceRegistry().alias_events();
}
size_t dng_stage3_workspace_registrations() {
  return stage3WorkspaceRegistry().registrations();
}

// R4 item 1. Published copy of the configured slot count, readable WITHOUT
// taking the pool mutex and without constructing the pool.
//
// This exists because consumers read the slot count from inside their own
// locks on a per-decode path — e.g. the Metal queue pool (dng_metal_context.cpp,
// inside pool_lock()). Calling the pool accessor from there would nest a second
// mutex under theirs AND could construct the whole slot pool as a side effect
// of asking a bookkeeping question. An atomic gives the same liveness with
// neither hazard.
//
// Seeded to 0 = "no pool yet"; readers fall back to the configured default.
static std::atomic<size_t> g_configured_slots{0};

size_t dng_decode_slot_count_relaxed() {
  const size_t published = g_configured_slots.load(std::memory_order_relaxed);
  return published > 0 ? published : PipelineConfig::decodeSlotCount();
}

// Instrumentation only. The RAW value of g_configured_slots —
// 0 meaning "never published" — with NO fallback to the configured default and
// NO side effect. The accessor directly above cannot serve this purpose: it
// substitutes PipelineConfig::decodeSlotCount() when the atomic is 0, so it can
// never report the "not published yet" state that is the whole subject here.
//
// It exists so the slot-pool-existence guard swap is MECHANICALLY CHECKABLE rather than argued.
// A test constructs the pool through a path that does not publish (the same shape
// as the decode path) and then asserts this reads 0 — i.e. the
// frozen spec's `g_configured_slots != 0` predicate would SKIP the DNG idle
// half — while dng_decode_slot_pool_exists() reads true and the half FIRES.
// Without this accessor that discrimination could only be asserted by reading
// the source, which is exactly the kind of claim that rots silently.
size_t dng_decode_published_slot_count_raw() {
  return g_configured_slots.load(std::memory_order_relaxed);
}

// R4 item 1 (ruling r-5): live reconfiguration of the slot pool. Clamping is
// the CALLER's job (dng_ffi_api.cpp bounds it only by the allocation-sanity
// constant, per ruling r-6 — there is deliberately no memory-derived clamp);
// this entry applies whatever it is given, floored at 1.
void dng_decode_resize_slots(size_t n) {
  if (n < 1) n = 1;
  decodeSlotPool().resize(n);
  g_configured_slots.store(n, std::memory_order_relaxed);
  // This is the single existing funnel for
  // lane-width changes (its only caller is dng_ffi_api.cpp's
  // dng_decode_configure_slots). The persistent device arena is budgeted
  // here — configuration sets the ceiling, allocation happens lazily on each
  // lane's first decode. Do not add a second
  // hook site elsewhere.
  ceyx::raw_persistent_device_arena_configure_lane_count(n);
}

// Idle-release the scratch of FREE decode contexts
// in excess of `floor`. Returns bytes released.
//
// THIS IS A SECOND ENTRY ON THE SLOT POOL, BUT NOT A SECOND LANE-WIDTH POLICY.
// It changes no target_, admits nothing, erases no context, and leaves
// dng_decode_resize_slots directly above as the single width funnel. Read that
// function's comment before adding anything here.
//
// Callers must guarantee decode quiescence; the free-list eligibility rule is a
// backstop, not a lock. Reached only from ceyx_native_idle_shrink, the one
// native idle funnel.
size_t dng_decode_decommit_free_slots_to_floor(size_t floor) {
  // Never construct the pool to answer this. A pure-RAW session has no DNG
  // contexts to reclaim and must not build the pool for an idle
  // timer's bookkeeping question.
  if (!dng_decode_slot_pool_exists()) return 0;
  return decodeSlotPool().decommit_free_to_floor(floor);
}

// Reports the CONFIGURED count (target_), not the container size. This is the
// load-bearing choice for the existing gate: test_concurrent_decode asserts
// bodyHighWater <= dng_decode_slot_count(). Reporting contexts_.size() would
// keep that gate green through a narrowing purely because surplus contexts had
// not been reclaimed yet; reporting target_ asserts against what the user
// actually asked for.
size_t dng_decode_slot_count() {
  const size_t n = decodeSlotPool().configured_slots();
  g_configured_slots.store(n, std::memory_order_relaxed);
  return n;
}
size_t dng_decode_physical_slot_count() {
  return decodeSlotPool().physical_slots();
}
size_t dng_decode_in_flight_count() { return decodeSlotPool().in_flight(); }
size_t dng_decode_max_in_flight_observed() {
  return decodeSlotPool().high_water_in_flight();
}

// Decommit bookkeeping, for the probe. A call count that moves
// with zero contexts touched is the degenerate case (free_.size() <= floor),
// which is success; a call count that never moves means the idle path is not
// wired at all.
size_t dng_decode_decommit_call_count() {
  if (!dng_decode_slot_pool_exists()) return 0;
  return decodeSlotPool().decommit_calls();
}
size_t dng_decode_contexts_decommitted_count() {
  if (!dng_decode_slot_pool_exists()) return 0;
  return decodeSlotPool().contexts_decommitted();
}

namespace {

// ScopedRgbaCheckout is DELETED. Its whole job was to return a
// pool-owned buffer on a failure path. With the pool gone, the Stage4 output is
// always the caller's buffer, which the library must never release on ANY path
// -- so there is nothing left to guard, and no guard is the correct shape. It
// is not replaced by a defensive no-op: a guard that guards nothing invites a
// future reader to give it something to do.

// Acquire the Stage4 output buffer: an interleaved RGBA8 buffer from the
// checkout-style output pool. RGB8 output no longer exists.
// Reuses an already-set ptr (e.g. a device-handoff fallback re-entering
// runStage4ToRgb) to avoid leaking a previously checked-out buffer.
// R2 sized decode: the single place that decides the Stage4 MaximumSize cap.
// maxDim <= 0, or a maxDim at least as large as the input, yields exactly the
// previous expression (max of input extents) — so the full-resolution path is
// unchanged by construction rather than by inspection.
// The single definition of "what max_dim actually applies".
//
// Only the Bayer/CFA route builds a Stage3 image and can reach the scaled
// Stage4 kernel. Non-Bayer (lossy) input has no Stage3 image at all, so a sized
// request degrades to full resolution here — once, at the routing point, rather
// than at each downstream SetMaximumSize. Loud by design: a silently cropped or
// silently full-size result is the failure mode this whole path exists to
// avoid.
//
// dng_pipeline_probe_output_size and decodeStages MUST both call this. A second
// copy of this rule is how a lossy DNG gets an under-sized caller buffer: the
// probe would predict a scaled extent, the decode would produce a full-size
// one, and the mismatch would surface as a refused decode at best.
int32_t effectiveMaxDimFor(bool isBayer, int32_t maxDim) {
  if (maxDim > 0 && !isBayer) {
    std::cerr << "[Pipeline] sized decode unsupported for this path; "
                 "falling back to full resolution\n";
    return 0;
  }
  return maxDim;
}

uint32_t stage4MaximumSize(uint32_t inputWidth, uint32_t inputHeight,
                           int32_t maxDim) {
  const uint32_t full = std::max(inputWidth, inputHeight);
  if (maxDim <= 0) {
    return full;
  }
  const uint32_t requested = static_cast<uint32_t>(maxDim);
  return requested < full ? requested : full;
}

// This no longer ACQUIRES anything -- it validates that the caller's
// buffer is present and large enough. The name is kept because every call site
// reads "can I write Stage4 output here?", which is still exactly what it
// answers. A null ptr used to mean "allocate from the pool"; with the pool
// deleted it means the caller supplied no destination, which is a hard refusal
// rather than a silent fallback -- falling back would be the library allocating
// full-resolution RGBA output, the precise thing this campaign removed.
bool acquireStage4OutputBuffer(uint32_t width, uint32_t height,
                               uint8_t *&ptr, size_t &size,
                               int32_t output_format) {
  // The floor is the FORMAT's byte count, from the one sizing oracle --
  // w*h*4 for rgba8 exactly as before, the yuv420 layout byte count for yuv420.
  // Keeping the *4 here would refuse every yuv420 decode with a buffer that is
  // in fact correctly sized, and (in the opposite direction, had the check been
  // dropped) is precisely the 4-B/px-into-a-1.5-B/px-destination overrun that
  // the earlier route refusal existed to prevent.
  const int64_t need_signed = ceyx::output_format_byte_count(
      output_format, static_cast<int32_t>(width), static_cast<int32_t>(height));
  if (need_signed < 0) {
    fprintf(stderr, "[Pipeline] acquireStage4OutputBuffer: unknown output "
            "format %d; refusing\n", output_format);
    return false;
  }
  const size_t need = static_cast<size_t>(need_signed);
  if (!ptr) {
    fprintf(stderr, "[Pipeline] acquireStage4OutputBuffer: no caller buffer; "
            "the library does not allocate decode output\n");
    return false;
  }
  // M-8: size check. Within a single decode all calls share the same W/H (from
  // ParsedDngMetadata); this also covers a device-handoff fallback re-entering
  // with the buffer already set.
  if (size < need) {
    fprintf(stderr, "[Pipeline] acquireStage4OutputBuffer: buffer size %zu < "
            "needed %zu; refusing\n", size, need);
    return false;
  }
  return true;
}

// The pool-warming helper that lived here is DELETED outright, not
// left as an empty function. After its RGB8 half and then its RGBA half were removed, all
// that remained was the per-size `alreadyWarmed` cache whose only purpose was
// to skip the two memsets that are now gone. A warm entry point that warms
// nothing is exactly the silently-inert shape this contract exists to remove.
// The warmedW/warmedH statics died with it. The page pre-commit it provided is
// served by the Dart pool writing to its own buffer.

class ScopedStage2DeviceHandoff {
 public:
  // Mutex rework: the signature gains the host so the guard can
  // reach the per-decode context. No session mutex: the state is per-decode,
  // so publish -> consume -> reset cannot interleave with another decode's
  // sequence.
  ScopedStage2DeviceHandoff(dng_host &host, bool enabled) : host_(host) {
    halide_stage2_ol2_clear_device_handoff(host_);
    halide_stage2_ol2_set_device_handoff_enabled(host_, enabled);
  }

  ~ScopedStage2DeviceHandoff() {
    halide_stage2_ol2_set_device_handoff_enabled(host_, false);
  }

 private:
  dng_host &host_;
};

// Zero-copy Stage2 borrow for contiguous dng_simple_image.
// Stage2 images produced by Adobe DNG SDK are row-major contiguous interleaved
// uint16 (Bayer: one plane), so we can borrow the pointer directly and skip
// the 48MB memcpy (84ms).
bool borrowStage2Bayer16(dng_image *stage2,
                         uint16_t *&src,
                         uint32_t &width,
                         uint32_t &height,
                         uint32_t &planes) {
  if (!stage2) return false;
  if (stage2->PixelType() != ttShort) return false;
  auto *simple = dynamic_cast<dng_simple_image *>(stage2);
  if (!simple) return false;
  dng_pixel_buffer pb;
  simple->GetPixelBuffer(pb);
  if (pb.fPixelType != ttShort || pb.fPixelSize != sizeof(uint16_t))
    return false;
  if (pb.fPlanes < 1) return false;
  if (pb.fPlaneStep != 1) return false;
  const int32 W = static_cast<int32>(pb.fArea.W());
  const int32 H = static_cast<int32>(pb.fArea.H());
  if (W <= 0 || H <= 0) return false;
  if (pb.fRowStep != W * static_cast<int32>(pb.fPlanes)) return false;
  if (pb.fColStep != static_cast<int32>(pb.fPlanes)) return false;
  if (!pb.fData) return false;
  src = static_cast<uint16_t *>(pb.fData);
  width = static_cast<uint32_t>(W);
  height = static_cast<uint32_t>(H);
  planes = pb.fPlanes;
  return true;
}

// Stage2 as one contiguous interleaved uint16 image: borrowed when the SDK
// image already has that layout, otherwise copied into `stage2FallbackData`
// (caller-owned, must outlive the upload that reads it).
bool extractStage2Bayer16(dng_image *stage2,
                          uint16_t *&stage2Ptr,
                          std::vector<uint16_t> &stage2FallbackData,
                          uint32_t &width,
                          uint32_t &height,
                          uint32_t &planes,
                          DngPipelineStage3Timing *timing) {
  const auto extractStart = Clock::now();
  bool borrowed = borrowStage2Bayer16(stage2, stage2Ptr, width, height, planes);
  if (!borrowed) {
    if (!copyImageToInterleaved16(stage2, stage2FallbackData, width, height,
                                  planes)) {
      return false;
    }
    stage2Ptr = stage2FallbackData.data();
  }
  const auto extractEnd = Clock::now();
  if (timing) {
    timing->extract_stage2_ms =
        std::chrono::duration<double, std::milli>(extractEnd - extractStart)
            .count();
  }
  return true;
}

// The one upload of the host Stage2 (`pixels`, dense interleaved, from
// extractStage2Bayer16) for the device stages that read it: a 2-D buffer for
// one plane (the Stage3 mosaic), 3-D interleaved otherwise (the LinearRaw
// opcode chain seed). The host pixels are not read after this returns.
bool uploadHostStage2(const uint16_t *pixels, uint32_t width, uint32_t height,
                      uint32_t planes, ceyx::DeviceSourceUpload &upload) {
  const int w = static_cast<int>(width);
  const int p = static_cast<int>(planes);
  const halide_dimension_t shape[3] = {
      {0, w, p, 0}, {0, static_cast<int>(height), w * p, 0}, {0, p, 1, 0}};
  const size_t row_bytes = static_cast<size_t>(width) * planes * sizeof(uint16_t);
  upload.stage(ceyx::raw_persistent_device_arena_for_current_lane(), pixels, row_bytes,
               height, planes == 1 ? 2 : 3, shape, row_bytes * height);
  const int rc = upload.upload();
  if (rc != 0) {
    std::cerr << "[Pipeline] Stage2 upload of " << width << "x" << height << "x"
              << planes << " uint16 failed: Halide rc=" << rc << " (expected 0)\n";
    return false;
  }
  return true;
}

// Stage3 of a Bayer negative, on the device. A sole WarpRectilinear in
// OpcodeList3 is fused into the demosaic kernel, or, when Stage 4 renders
// unscaled from the device, into the Stage-4 colour kernel (no Stage 3 is
// dispatched at all); any other OpcodeList3 runs on the GPU opcode chain
// seeded with the demosaic output. Owns the device allocation and the device
// Stage2 mosaic the kernels read.
struct BayerStage3OnDevice {
  DngStage3DeviceHandle *handle = nullptr;
  std::vector<uint16_t> stage2_copy;
  // The Stage2 mosaic on the device (2-D uint16); outlives the handle.
  ceyx::DeviceSourceUpload mosaic;
  // True when OpcodeList3 still has opcodes to apply (not fused).
  bool opcodes_pending = false;
  // Non-null exact_warp: the warp is fused into Stage 4, which renders
  // `mosaic` with this source; no chain.
  FusedMosaicSource stage4_source;
  // Registered for the handle's whole life; released BEFORE the handle so a
  // later decode can never see a stale entry for a freed allocation.
  std::unique_ptr<ScopedStage3Workspace> exclusivity_scope;
  // The current Stage3: the dispatch output, then each OpcodeList3 step's.
  std::unique_ptr<DngDeviceOpcodeChain> chain;

  BayerStage3OnDevice() = default;
  BayerStage3OnDevice(const BayerStage3OnDevice &) = delete;
  BayerStage3OnDevice &operator=(const BayerStage3OnDevice &) = delete;
  ~BayerStage3OnDevice() {
    exclusivity_scope.reset();
    chain.reset();
    dng_stage3_device_release(handle);
  }
};

// Colour count of the CFA the Bayer Stage 3 kernels demosaic (R, G, B).
constexpr uint32_t kStage3CfaColorCount = 3;

bool dispatchBayerStage3(dng_host &host,
                         dng_negative &negative,
                         const PipelineConfig &config,
                         DngPipelineStage3Timing *timing,
                         BayerStage3OnDevice &stage3,
                         bool host_step_follows,
                         bool stage4_renders_unscaled) {
  if (!requireGpuBackend("Stage3")) {
    return false;
  }
  // The Stage 3/4 kernels are 3-channel: a CFA of any other colour count (for
  // example a 4-colour RGBE pattern, which resolveCfaPhase accepts) would
  // render wrong colours with no error.
  const dng_mosaic_info *mosaicInfo = negative.GetMosaicInfo();
  if (!mosaicInfo || mosaicInfo->fColorPlanes != kStage3CfaColorCount) {
    std::cerr << "[Pipeline] Stage3 refused: expected a CFA with "
              << kStage3CfaColorCount << " colours, got "
              << (mosaicInfo ? std::to_string(mosaicInfo->fColorPlanes)
                             : std::string("no mosaic info"))
              << "\n";
    return false;
  }
  dng_image *stage2 = const_cast<dng_image *>(negative.Stage2Image());
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t planes = 0;
  uint16_t *stage2Ptr = nullptr;
  if (!extractStage2Bayer16(stage2, stage2Ptr, stage3.stage2_copy, width,
                            height, planes, timing)) {
    return false;
  }
  if (planes != 1) {
    std::cerr << "[Pipeline] Stage3 needs a 1-plane Bayer Stage2, got " << planes
              << " planes\n";
    return false;
  }

  int cfaRedX = 0;
  int cfaRedY = 0;
  if (!resolveCfaPhase(negative, cfaRedX, cfaRedY)) {
    return false;
  }

  const dng_opcode_list &opcodeList3 = negative.OpcodeList3();
  WarpRectilinearParams warpParams;
  bool fuseWarp = false;
  if (config.route.fused_demosaic_warp && opcodeList3.Count() == 1 &&
      opcodeList3.Entry(0).OpcodeID() == dngOpcode_WarpRectilinear) {
    const auto setupStart = Clock::now();
    fuseWarp = extractWarpRectilinearParams(
        static_cast<const dng_opcode_WarpRectilinear &>(opcodeList3.Entry(0)),
        negative.PixelAspectRatio(), warpParams);
    if (timing) {
      timing->fast_warp_setup_ms =
          std::chrono::duration<double, std::milli>(Clock::now() - setupStart)
              .count();
    }
  }
  stage3.opcodes_pending = !fuseWarp && opcodeList3.Count() != 0;
  const bool stage3_stays_on_device =
      !host_step_follows && config.route.stage3_stage4_device_handoff;

  const auto dispatchStart = Clock::now();
  if (!uploadHostStage2(stage2Ptr, width, height, planes, stage3.mosaic)) {
    return false;
  }
  const halide_buffer_t *mosaic = stage3.mosaic.kernel_source().raw_buffer();
  if (fuseWarp && stage3_stays_on_device && stage4_renders_unscaled) {
    // The warp is evaluated inside the Stage-4 colour kernel: the uploaded
    // mosaic and the warp inputs, dispatch nothing here.
    stage3.handle = dng_stage3_device_prepare_warp_render(mosaic, warpParams);
    if (!stage3.handle) {
      std::cerr << "[Pipeline] Stage3 warp inputs for the fused warp render failed\n";
      return false;
    }
    stage3.exclusivity_scope = std::make_unique<ScopedStage3Workspace>(
        stage3.handle, stage3WorkspaceOwner(host));
    stage3.stage4_source.red_x = cfaRedX;
    stage3.stage4_source.red_y = cfaRedY;
    stage3.stage4_source.exact_warp = dng_stage3_device_warp_inputs(stage3.handle);
    return true;
  }
  stage3.handle = dng_stage3_device_dispatch(
      mosaic, fuseWarp ? &warpParams : nullptr, cfaRedX, cfaRedY,
      ceyx::raw_persistent_device_arena_for_current_lane(),
      stage3_stays_on_device);
  if (timing) {
    const double ms = std::chrono::duration<double, std::milli>(
                          Clock::now() - dispatchStart)
                          .count();
    (fuseWarp ? timing->fused_demosaic_warp_ms : timing->demosaic_ms) = ms;
  }
  if (!stage3.handle) {
    std::cerr << "[Pipeline] Stage3 device dispatch failed\n";
    return false;
  }
  stage3.exclusivity_scope = std::make_unique<ScopedStage3Workspace>(
      stage3.handle, stage3WorkspaceOwner(host));
  stage3.chain = std::make_unique<DngDeviceOpcodeChain>(DngDeviceImage{
      dng_stage3_device_buffer(stage3.handle),
      dng_rect(static_cast<int32>(height), static_cast<int32>(width)), 3});
  return true;
}

// One device-to-host copy of the current device Stage3 into a new host SDK
// image: the step before the host-source Stage4 (a test route selector) and
// the harness, both after OpcodeList3.
bool copyStage3ToHostImage(dng_host &host, BayerStage3OnDevice &stage3,
                           AutoPtr<dng_image> &image,
                           DngPipelineStage3Timing *timing) {
  const DngDeviceImage &device = stage3.chain->current();
  const uint32_t width = static_cast<uint32_t>(device.buf->dim[0].extent);
  const uint32_t height = static_cast<uint32_t>(device.buf->dim[1].extent);

  const auto makeStart = Clock::now();
  image.Reset(allocStage3Image(host, width, height, device.planes).Release());
  auto *simple = dynamic_cast<dng_simple_image *>(image.Get());
  if (!simple) return false;
  dng_pixel_buffer pixels;
  simple->GetPixelBuffer(pixels);
  if (pixels.fPixelType != ttShort ||
      pixels.fColStep != static_cast<int32>(device.planes) || pixels.fPlaneStep != 1 ||
      !pixels.fData) {
    return false;
  }
  const auto copyStart = Clock::now();
  dngRaceDelay();
  if (!dng_opcode_gpu_copy_to_host(device, static_cast<uint16_t *>(pixels.fData),
                                   pixels.fRowStep)) {
    std::cerr << "[Pipeline] Stage3 device-to-host copy failed\n";
    return false;
  }
  if (timing) {
    using Ms = std::chrono::duration<double, std::milli>;
    timing->make_image_ms += Ms(copyStart - makeStart).count();
    timing->inject_put_ms += Ms(Clock::now() - copyStart).count();
  }
  return true;
}

// OpcodeList3 of a Bayer negative on the GPU opcode chain, when it was not
// fused into the dispatch. No host step: a step that fails is a decode error.
bool runOpcodeList3OnDevice(dng_host &host, dng_negative &negative,
                            BayerStage3OnDevice &stage3,
                            DngPipelineStage3Timing *timing) {
  if (!stage3.opcodes_pending) return true;
  const auto start = Clock::now();
  const bool ok =
      dng_opcode_gpu_apply_list(host, negative, negative.OpcodeList3(), *stage3.chain);
  if (timing) {
    timing->apply_opcode3_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  }
  return ok;
}

// The finished Stage3 as the negative's host Stage3 image (one copy from the
// device).
bool setHostStage3Image(dng_host &host, dng_negative &negative,
                        BayerStage3OnDevice &stage3,
                        DngPipelineStage3Timing *timing) {
  AutoPtr<dng_image> image;
  if (!copyStage3ToHostImage(host, stage3, image, timing)) {
    return false;
  }
  negative.SetStage3Image(image);
  return true;
}

bool runSdkStage3(dng_host &host,
                  dng_negative &negative,
                  DngPipelineStage3Timing *timing) {
  const auto start = Clock::now();
  negative.BuildStage3Image(host);
  const auto end = Clock::now();
  if (timing) {
    timing->sdk_build_ms = std::chrono::duration<double, std::milli>(end - start).count();
    timing->total_ms = timing->sdk_build_ms;
  }
  return true;
}

// Host Stage3 image into the negative: the device Stage3 plus the host step for
// a Bayer negative, the SDK build otherwise. Used by decodeStages' host routes
// and by dng_pipeline_run_stage3.
bool runStage3WithConfig(dng_host &host,
                         dng_negative &negative,
                         bool use_halide_bayer,
                         const PipelineConfig &config,
                         DngPipelineStage3Timing *timing) {
  if (timing) {
    *timing = DngPipelineStage3Timing{};
  }
  if (!use_halide_bayer) {
    return runSdkStage3(host, negative, timing);
  }
  const auto start = Clock::now();
  BayerStage3OnDevice stage3;
  if (!dispatchBayerStage3(host, negative, config, timing, stage3,
                           /*host_step_follows=*/true,
                           /*stage4_renders_unscaled=*/false) ||
      !runOpcodeList3OnDevice(host, negative, stage3, timing) ||
      !setHostStage3Image(host, negative, stage3, timing)) {
    return false;
  }
  if (timing) {
    timing->total_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  }
  return true;
}

struct ParsedDngMetadata {
  bool isBayer;
  uint32_t inputWidth;
  uint32_t inputHeight;
};

bool parseDngFile(ConcurrentDngHost &host,
                  dng_file_stream &stream,
                  dng_info &info,
                  AutoPtr<dng_negative> &negative,
                  ParsedDngMetadata &metadata,
                  Clock::time_point &decodeStart,
                  DngPipelineResult &result) {
  info.Parse(host, stream);
  info.PostParse(host);
  if (!info.IsValidDNG() || info.fMainIndex >= info.fIFDCount) {
    result.error_code = kDngErrParseFailed;
    return false;
  }

  dng_negative *negativeRaw = host.Make_dng_negative();
  negative.Reset(negativeRaw);
  negative->Parse(host, stream, info);
  negative->PostParse(host, stream, info);

  const dng_ifd &rawIFD = *info.fIFD[info.fMainIndex];
  metadata.isBayer = rawIFD.fPhotometricInterpretation == piCFA;
  metadata.inputWidth = rawIFD.fImageWidth;
  metadata.inputHeight = rawIFD.fImageLength;
  decodeStart = Clock::now();
  negative->ReadStage1Image(host, stream, info);
  return true;
}

// Every DNG reaches Stage4 through the device runner. Routes, all complete:
//   Bayer, OpcodeList3 a sole WarpRectilinear, unscaled: no Stage3; the
//     Stage4 colour kernel demosaics the mosaic and evaluates the warp
//     (dng_bayer_warp_fused_render).
//   Bayer, OpcodeList3 empty, or a sole WarpRectilinear scaled: Stage3 on the
//     device, Stage4 straight from that device buffer.
//   Bayer, any other OpcodeList3: Stage3 on the device, OpcodeList3 on the GPU
//     opcode chain, Stage4 from the chain's last buffer.
//   Non-Bayer: the Stage2 MapPolynomial device result (or one upload of the
//     host Stage2) seeds the GPU opcode chain, OpcodeList3 runs on it, Stage4
//     reads the chain's last buffer.
// No route copies Stage3 to the host. Test selectors: the env route switches
// (DNG_FUSED_DEMOSAIC_WARP, DNG_STAGE3_STAGE4_DEVICE_HANDOFF,
// DNG_STAGE2_STAGE4_DEVICE_HANDOFF) only force the host-source Stage4 or the
// host Stage2 upload for an input the device route could serve. A failure on
// any route is a decode error.
bool decodeStages(ConcurrentDngHost &host,
                  const PipelineConfig &config,
                  dng_negative &negative,
                  const ParsedDngMetadata &metadata,
                  int32_t maxDim,
                  const Clock::time_point &decodeStart,
                  DngPipelineResult &result,
                  int32_t exif_orientation,
                  int32_t output_format,
                  const Stage4DeviceFrameConsumer *device_frame_consumer) {
  const bool isBayer = metadata.isBayer;
  const uint32_t inputWidth = metadata.inputWidth;
  const uint32_t inputHeight = metadata.inputHeight;

  // R2 sized decode: only the Bayer/CFA route builds a Stage3 image and can
  // reach the scaled Stage4 kernel. Non-Bayer (lossy) input has no Stage3 image
  // at all, so a sized request degrades to full resolution here — once, at the
  // routing point, rather than at each downstream SetMaximumSize. Loud by
  // design: a silently cropped or silently full-size result is the failure mode
  // this whole path exists to avoid.
  const int32_t effectiveMaxDim = effectiveMaxDimFor(isBayer, maxDim);

  // Lazy actual-size prewarm: fire the batched polynomial3 kernel at the
  // real image dimensions now that they are known.  This ensures Metal has
  // compiled and cached the pipeline state for (inputWidth × inputHeight)
  // before BuildStage2Image triggers the real MapPolynomial dispatch, saving
  // ~40ms on the first decode of a given resolution.  The call is a no-op on
  // Bayer images (no MapPolynomial in OpcodeList2) and on repeated decodes of
  // the same size (per-size cache in halide_prewarm_polynomial3_for_size).
  if (!isBayer) {
    const int prewarmRc = halide_prewarm_polynomial3_for_size(
        host, static_cast<int>(inputWidth), static_cast<int>(inputHeight));
    if (prewarmRc != 0) {
      result.error_code = kDngErrOl2DispatchFailed;
      std::cerr << "[Pipeline] OL2 prewarm failed rc=" << prewarmRc << "\n";
      return false;
    }
  }

  {
    // Stage2 stays on the device: OpcodeList3 and Stage4 read it there.
    const bool enableStage2DeviceHandoff =
        !isBayer && config.route.stage2_stage4_device_handoff;
    ScopedStage2DeviceHandoff guard(host, enableStage2DeviceHandoff);
    // M-6: clear any stale dispatch-failure flag before entering BuildStage2.
    halide_stage2_ol2_clear_dispatch_failure(host);
    dngRaceDelay();  // widen the clear -> BuildStage2 -> check window (B1)
    negative.BuildStage2Image(host);
    // M-6: check the dispatch-failure flag set by the OL2 bridge (status-return
    // path, replaces the old DngOl2DispatchError throw-as-control-flow).
    if (halide_stage2_ol2_dispatch_failed(host)) {
      result.error_code = kDngErrOl2DispatchFailed;
      std::cerr << "[Pipeline] OL2 dispatch failed (status-return)\n";
      return false;
    }
  }

  // Stage4 renderer and output buffer, shared by every route. The buffer is
  // sized by OUTPUT extent (equal to the input extent at full resolution).
  dng_render renderer(host, negative);
  renderer.SetMaximumSize(
      stage4MaximumSize(inputWidth, inputHeight, effectiveMaxDim));
  renderer.SetFinalPixelType(ttByte);
  renderer.SetFinalSpace(dng_space_sRGB::Get());
  uint32_t plannedW = inputWidth;
  uint32_t plannedH = inputHeight;
  dng_render_stage4_output_size(negative, renderer, plannedW, plannedH);
  // A device-frame consumer is the destination itself: no host buffer.
  if (device_frame_consumer == nullptr &&
      !acquireStage4OutputBuffer(plannedW, plannedH, result.rgba_ptr,
                                 result.rgba_size, output_format)) {
    result.error_code = kDngErrStage4Failed;
    return false;
  }

  DngPipelineStage3Timing stage3Timing;
  bool stage4Ok = false;
  if (isBayer) {
    BayerStage3OnDevice stage3;
    // Stage 4 renders the crop 1:1 (the unscaled kernels; no fused scaled
    // kernel exists).
    if (!dispatchBayerStage3(host, negative, config, &stage3Timing, stage3,
                             /*host_step_follows=*/false,
                             dng_render_stage4_renders_unscaled(negative, renderer))) {
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    if (!runOpcodeList3OnDevice(host, negative, stage3, &stage3Timing)) {
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    if (!config.route.stage3_stage4_device_handoff) {
      if (!setHostStage3Image(host, negative, stage3, &stage3Timing)) {
        result.error_code = kDngErrStage3Failed;
        return false;
      }
      stage4Ok = render_stage4_halide_from_stage3_image(
          host, negative, renderer, config, result.rgba_ptr, result.rgba_size,
          result.width, result.height, exif_orientation, output_format,
          device_frame_consumer);
    } else if (stage3.stage4_source.exact_warp != nullptr) {
      // The mosaic upload is complete from here on (same race window).
      dngRaceDelay();
      stage4Ok = render_stage4_halide_from_device_buffer(
          host, negative, renderer, stage3.mosaic.kernel_source().raw_buffer(),
          1.0f / 65535.0f, config, result.rgba_ptr, result.rgba_size,
          result.width, result.height, exif_orientation, output_format,
          device_frame_consumer, &stage3.stage4_source);
    } else {
      // The Stage3 device buffer is complete from here on; this is the window
      // in which a second decode writing it would corrupt this decode.
      dngRaceDelay();
      stage4Ok = render_stage4_halide_from_device_buffer(
          host, negative, renderer, stage3.chain->current().buf,
          1.0f / 65535.0f, config, result.rgba_ptr, result.rgba_size,
          result.width, result.height, exif_orientation, output_format,
          device_frame_consumer);
    }
  } else {
    // The chain's seed: the OpcodeList2 device result, or one upload of the
    // host Stage2 (no OpcodeList2 device result, or its selector is off).
    // The upload is the chain's seed, so it outlives the chain.
    ceyx::DeviceSourceUpload stage2Upload;
    std::vector<uint16_t> stage2Copy;
    DngDeviceOpcodeChain chain{DngDeviceImage{}};
    Stage2Opcode2DeviceHandoff handoff;
    float srcScale = 0.0f;
    if (halide_stage2_ol2_get_device_handoff(host, handoff)) {
      // The opcode kernels use the SDK conversions of a 65535 pixel range.
      const uint32_t neededRange = negative.OpcodeList3().Count() != 0 ? 0xFFFF : handoff.pixel_range;
      if (handoff.planes < 3 || handoff.pixel_range == 0 || handoff.pixel_range != neededRange) {
        std::cerr << "[Pipeline] Stage2 device result planes=" << handoff.planes
                  << " pixel_range=" << handoff.pixel_range
                  << " (expected >= 3 planes; range 65535 with OpcodeList3)\n";
        halide_stage2_ol2_clear_device_handoff(host);
        result.error_code = kDngErrStage3Failed;
        return false;
      }
      chain.replace(DngDeviceImage{
          handoff.device_buffer,
          dng_rect(static_cast<int32>(handoff.height), static_cast<int32>(handoff.width)),
          handoff.planes});
      srcScale = 1.0f / static_cast<float>(handoff.pixel_range);
    } else {
      dng_image *stage2 = const_cast<dng_image *>(negative.Stage2Image());
      uint16_t *pixels = nullptr;
      uint32_t width = 0, height = 0, planes = 0;
      if (!stage2 || stage2->PixelRange() == 0 ||
          !extractStage2Bayer16(stage2, pixels, stage2Copy, width, height, planes,
                                /*timing=*/nullptr) ||
          !uploadHostStage2(pixels, width, height, planes, stage2Upload)) {
        std::cerr << "[Pipeline] Stage2 device seed failed: expected a non-empty 16-bit "
                     "Stage2 with a non-zero pixel range\n";
        result.error_code = kDngErrStage3Failed;
        return false;
      }
      chain.replace(DngDeviceImage{stage2Upload.kernel_source().raw_buffer(), stage2->Bounds(),
                                   planes});
      srcScale = 1.0f / static_cast<float>(stage2->PixelRange());
    }
    if (chain.current().planes < 3) {
      std::cerr << "[Pipeline] Stage2 image planes=" << chain.current().planes
                << " (expected >= 3 planes before OpcodeList3 and Stage 4)\n";
      halide_stage2_ol2_clear_device_handoff(host);
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    const auto ol3Start = Clock::now();
    const bool ol3Ok =
        dng_opcode_gpu_apply_list(host, negative, negative.OpcodeList3(), chain);
    stage3Timing.apply_opcode3_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - ol3Start).count();
    stage4Ok = ol3Ok &&
               render_stage4_halide_from_device_buffer(
                   host, negative, renderer, chain.current().buf, srcScale, config,
                   result.rgba_ptr, result.rgba_size, result.width, result.height,
                   exif_orientation, output_format, device_frame_consumer);
    halide_stage2_ol2_clear_device_handoff(host);
    if (!ol3Ok) {
      result.error_code = kDngErrStage3Failed;
      return false;
    }
  }

  result.decode_ms = std::chrono::duration<double, std::milli>(
                         Clock::now() - decodeStart)
                         .count();
  result.process_ms = 0;
  if (!stage4Ok) {
    std::cerr << "[Pipeline] Stage4 failed\n";
    result.error_code = kDngErrStage4Failed;
    return false;
  }
  result.error_code = kDngSuccess;
  return true;
}

} // namespace

// Mutex rework: the one definition of the context accessor,
// placed in the single translation unit that already sees both dng_host and
// ConcurrentDngHost. Declared in decode_context.h.
DecodeContext *dng_decode_context_for(dng_host &host) {
  // dynamic_cast, not static_cast: the harness paths construct a plain
  // dng_host, and a wrong answer here is silently catastrophic.
  auto *concurrent = dynamic_cast<ConcurrentDngHost *>(&host);
  return concurrent ? concurrent->decodeContext() : nullptr;
}

// The three C-linkage RGBA-pool bridges (acquire / release /
// checked_out_count) are DELETED along with the pool they forwarded to.

// Single-flight mutex serializing the public FFI entry points against the
// background warmup hook.  Both paths mutate shared native pools (RGBA output
// pool, polynomial scratch caches) and DeviceHandoffState; without this lock a
// warmup invoked from idle could race a concurrent decode and corrupt those
// shared resources.  Function-local static guarantees thread-safe init.
//
// Mutex rework (2026-09-03): a shared_mutex. WARMUP IS ALWAYS EXCLUSIVE (all
// five sub-steps) — that is what keeps the invariant above true. Decodes hold
// the SHARED lock and overlap; every item the exclusive decode lock used to
// protect now has its own guard.
static std::shared_mutex &pipelineSingleFlightMutex() {
  // Leaked on purpose: see pool_lock() in dng_metal_context.cpp (teardown-reachable).
  static std::shared_mutex *m = new std::shared_mutex();
  return *m;
}

void dngRaceDelay() {
  static const int delay_us = []() {
    const std::optional<std::string> v_value = ceyx::process_environment_variable("DNG_RACE_DELAY_US");
    const char *v = v_value ? v_value->c_str() : nullptr;
    return v ? std::atoi(v) : 0;
  }();
  if (delay_us > 0) {
    std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
  }
}

// L-4: atomic counter incremented at decode_to_rgb entry so warmup can
// cheaply detect a pending decode and yield between sub-steps.  Function-local
// static for thread-safe init matching pipelineSingleFlightMutex pattern.
static std::atomic<int> &pendingDecodeCount() {
  static std::atomic<int> count{0};
  return count;
}

// Persistent GPU pipeline cache, one contract on both backends: prepare
// eagerly creates the device and the cache object and returns the status
// bitmask (bit 4 = the cache file was loaded AND accepted this launch; a
// rejected or corrupted file does NOT set it).
// Vulkan: the VkPipelineCache of the Halide Vulkan runtime fork
// (native/halide_runtime_fork/README.md). Metal: the MTLBinaryArchive of
// metal_pipeline_archive.cpp, against the process Metal device.
#if defined(CEYX_HALIDE_VULKAN_BACKEND)
extern "C" int dng_vk_pipeline_cache_prepare(void);
static int preparePersistentPipelineCache() { return dng_vk_pipeline_cache_prepare(); }
#elif defined(CEYX_HALIDE_METAL_BACKEND)
extern "C" int dng_metal_pipeline_cache_prepare(void *device);
static int preparePersistentPipelineCache() {
  return dng_metal_pipeline_cache_prepare(ceyx::metal_shared_device_handle_ensure_created());
}
#else
#error "dng_pipeline.cpp needs a GPU backend (CEYX_HALIDE_VULKAN_BACKEND or CEYX_HALIDE_METAL_BACKEND)"
#endif

// The decode kernels prewarmed at (width, height), each with an identity warp
// on a zero mosaic into a scratch destination whose pages the readback also
// warms: the two-stage pair (the fused Stage3 kernel, then the Stage4 kernel
// from its device buffer; sized decodes and Bayer files without a sole warp),
// and the Stage-4 kernel with the warp fused in (unscaled Bayer decodes with a
// sole WarpRectilinear). Per-size cached; results are discarded. Caller holds
// the exclusive warmup lock.
static void prewarmDecodeKernelsForSize(int32_t width, int32_t height) {
  if (width <= 0 || height <= 0) return;
  // Leaked on purpose: see pool_lock() in dng_metal_context.cpp (teardown-reachable).
  static std::mutex &cacheMutex = *new std::mutex();
  static auto &warmed = *new std::set<std::pair<int32_t, int32_t>>();
  {
    std::lock_guard<std::mutex> lock(cacheMutex);
    if (!warmed.insert({width, height}).second) return;
  }
  const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
  // calloc: the zero pages arrive lazily on first touch (the upload).
  std::unique_ptr<uint16_t, decltype(&std::free)> mosaic(
      static_cast<uint16_t *>(std::calloc(pixels, sizeof(uint16_t))), &std::free);
  // A pool slot, so the prewarm takes the production destination arm.
  ceyx::GpuHostAllocation scratch{};
  if (!mosaic || !ceyx::gpu_host_memory_allocate(pixels * 4, &scratch)) return;
  // No lane arena: Halide uploads the mosaic itself.
  ceyx::DeviceSourceUpload upload;
  const halide_dimension_t shape[2] = {{0, width, 1, 0}, {0, height, width, 0}};
  upload.stage(/*lane_arena=*/nullptr, mosaic.get(), static_cast<size_t>(width) * sizeof(uint16_t),
               static_cast<uint32_t>(height), 2, shape, pixels * sizeof(uint16_t));
  if (upload.upload() != 0) {
    ceyx::gpu_host_memory_free(scratch.host);
    return;
  }
  const halide_buffer_t *device_mosaic = upload.kernel_source().raw_buffer();
  const WarpRectilinearParams identity = identityWarpRectilinearParams();
  DngStage3DeviceHandle *stage3 = dng_stage3_device_dispatch(
      device_mosaic, &identity, /*red_x=*/0, /*red_y=*/0,
      /*arena=*/nullptr, /*stage3_stays_on_device=*/true);
  if (stage3 != nullptr) {
    dng_render_stage4_prewarm_for_size(dng_stage3_device_buffer(stage3),
                                       /*fused_mosaic_source=*/nullptr, width, height,
                                       static_cast<uint8_t *>(scratch.host), pixels * 4);
    dng_stage3_device_release(stage3);
  }
  DngStage3DeviceHandle *warp_render =
      dng_stage3_device_prepare_warp_render(device_mosaic, identity);
  if (warp_render != nullptr) {
    FusedMosaicSource source;
    source.exact_warp = dng_stage3_device_warp_inputs(warp_render);
    dng_render_stage4_prewarm_for_size(upload.kernel_source().raw_buffer(), &source, width,
                                       height, static_cast<uint8_t *>(scratch.host), pixels * 4);
    dng_stage3_device_release(warp_render);
  }
  ceyx::gpu_host_memory_free(scratch.host);
}

bool dng_pipeline_warmup_for_size(int32_t width, int32_t height) {
  // L-4: warmup lock split — each sub-step acquires and releases
  // pipelineSingleFlightMutex independently so a pending decode can
  // interleave between steps rather than blocking for the full warmup
  // duration.  Pending-decode detection uses an atomic counter incremented
  // at decode_to_rgb entry; warmup yields early (returns true = no error)
  // when a decode is waiting, letting the decode proceed immediately while
  // the remaining prewarm steps run on a future idle call.

  // Step 1: GPU capability check.
  {
    std::unique_lock<std::shared_mutex> guard(pipelineSingleFlightMutex());
    if (!requireGpuBackend("warmup")) {
      return false;
    }
  }

  // Yield to pending decode between steps.
  if (pendingDecodeCount().load(std::memory_order_acquire) > 0) return true;

  // Step 2 (the output-pool page pre-commit) is DELETED with the pool.
  // It acquired one full-size RGBA buffer, memset it, and released it, purely
  // to fault the pages in ahead of the first decode. Those pages now belong to
  // a Dart-side CeyxNativeBufferPool buffer, so the pre-commit belongs there
  // too. Steps 1 and 3+ are unaffected.

  // User-approved trade-off, same on every backend: when the persistent
  // pipeline cache (VkPipelineCache / MTLBinaryArchive) was loaded from disk
  // this launch (cross-launch HIT, status bit 4), skip the full-size S3/S4
  // prewarm dispatches below — pipeline compilation, their main purpose, is
  // already served from the cache at first decode. Measured effect on Vulkan
  // (cc5bf709): second-launch warmup ~1500 → ~200-300ms; app-cold first
  // decode inherits the buffer-alloc/D2H staging cold cost (~560ms vs 428ms
  // with full prewarm) — a KNOWN, user-approved limitation; launch→first-image
  // total improves ~1550→~810ms. Keyed off bit 4 only: control (no cache
  // path), corrupted or driver-mismatched cache files all keep the full
  // prewarm. Defeatable via DNG_VK_SKIP_PREWARM_ON_HIT=0 on both backends (the
  // name predates the Metal archive; it is documented in
  // halide_runtime_fork/README.md).
  {
    const std::optional<std::string> defeat_value = ceyx::process_environment_variable("DNG_VK_SKIP_PREWARM_ON_HIT");
    const char *defeat = defeat_value ? defeat_value->c_str() : nullptr;
    const bool allowSkip = !(defeat && defeat[0] == '0' && defeat[1] == '\0');
    if (allowSkip) {
      const int cacheStatus = preparePersistentPipelineCache();
      if (pipelineVerbose()) {
        std::fprintf(stderr,
                     "[Warmup] pipeline cache prepare status=%d skip_prewarm=%d\n",
                     cacheStatus, (cacheStatus & 4) ? 1 : 0);
        std::fflush(stderr);
      }
      if (cacheStatus & 4) {
        // Pipelines come from the cache.
        return true;
      }
    }
  }

  // Step 3: Stage3 (fused demosaic + WarpRectilinear) and Stage4 GPU pipeline
  // prewarm, plus the Stage4 kernel with the warp fused in, at the actual size,
  // so the first decode of that resolution skips the pipeline-creation and
  // first-large-dispatch cold tax (measured on Vulkan for the two-stage pair:
  // Stage3 ~291 -> ~167 ms, Stage4 ~440 -> ~192 ms). Same body on every
  // backend.
  // Do NOT prewarm polynomial3 here. polynomial3 is the Stage2
  // lossy MapPolynomial pipeline; the lossless Bayer main path never
  // dispatches it, so building it during the startup warmup is ~300ms of pure
  // waste. Lossy decodes self-prewarm lazily at decodeStages() (`if (!isBayer)`
  // guard, per-size cached).
  {
    std::unique_lock<std::shared_mutex> guard(pipelineSingleFlightMutex());
    prewarmDecodeKernelsForSize(width, height);
  }

  if (pendingDecodeCount().load(std::memory_order_acquire) > 0) return true;

  // Step 3b: the same at common sensor-padded dimensions.
  // Lossless DNGs have a raw sensor area larger than the DefaultCropSize
  // (e.g., Sony RX100: sensor 6048×4024, crop 6000×4000 — 24px border per
  // side). The startup warmup receives crop dimensions from the Dart side, but
  // Stage3 dispatches at the full sensor resolution. Prewarm at
  // (crop_w + 48, crop_h + 24) covers the most common sensor margin pattern.
  {
    std::unique_lock<std::shared_mutex> guard(pipelineSingleFlightMutex());
    prewarmDecodeKernelsForSize(width + 48, height + 24);
  }

  return true;
}

// Public entry for harnesses (test_decode.cpp, test_sized_decode.cpp): the
// negative's host Stage3 image, built the way decodeStages' host routes build
// it. Loads PipelineConfig from env.
bool dng_pipeline_run_stage3(dng_host &host,
                             dng_negative &negative,
                             bool use_halide_bayer,
                             DngPipelineStage3Timing *timing) {
  const PipelineConfig config = PipelineConfig::loadFromEnv();
  return runStage3WithConfig(host, negative, use_halide_bayer, config, timing);
}

// Harness (dng_opcode_gpu_harness.h): the image the decode's OpcodeList3 GPU
// chain starts from. Bayer: the device demosaic, never fused with a warp.
bool dng_opcode_gpu_capture_pre_opcode3(dng_host &host, dng_negative &negative,
                                        AutoPtr<dng_image> &image) {
  const dng_mosaic_info *mosaic = negative.GetMosaicInfo();
  if (!mosaic || !mosaic->IsColorFilterArray()) {
    const dng_image *stage2 = negative.Stage2Image();
    if (!stage2) return false;
    image.Reset(stage2->Clone());
    return true;
  }
  PipelineConfig config = PipelineConfig::loadFromEnv();
  config.route.fused_demosaic_warp = false;
  BayerStage3OnDevice stage3;
  return dispatchBayerStage3(host, negative, config, nullptr, stage3,
                             /*host_step_follows=*/true,
                             /*stage4_renders_unscaled=*/false) &&
         copyStage3ToHostImage(host, stage3, image, nullptr);
}

// Harness (dng_opcode_gpu_harness.h): the device Stage 2, downloaded once.
bool dng_stage2_device_build(dng_host &host, dng_negative &negative, AutoPtr<dng_image> &output,
                             DngStage2DeviceBuildInfo *info) {
  auto *ceyxNegative = dynamic_cast<CeyxNegative *>(&negative);
  if (ceyxNegative == nullptr) {
    std::cerr << "[Stage2Device] expected a negative from ConcurrentDngHost::Make_dng_negative, "
                 "got a plain dng_negative\n";
    return false;
  }
  const auto deviceToHost = [](uint64_t &bytes) {
    uint64_t allBytes[4] = {}, allCounts[4] = {};
    ceyx_debug_gpu_transfer_counters(allBytes, allCounts);
    const int kind = static_cast<int>(ceyx::GpuTransferKind::kDeviceToHost);
    bytes = allBytes[kind];
    return allCounts[kind];
  };
  DeviceStage2 stage2;
  uint64_t bytesBefore = 0, bytesAfter = 0;
  const uint64_t copiesBefore = deviceToHost(bytesBefore);
  const bool built = ceyxNegative->BuildStage2OnDevice(host, stage2);
  const uint64_t copiesAfter = deviceToHost(bytesAfter);
  if (info) {
    info->seed_pixel_range = stage2.seed_image.pixel_range;
    info->seed_source_pixel_type = stage2.seed_image.source_pixel_type;
    info->seed_element_bytes =
        static_cast<uint32_t>(dng_opcode_gpu_storage_bytes(stage2.seed_image.storage_type));
    info->transfers.device_to_host_copies = copiesAfter - copiesBefore;
    info->transfers.device_to_host_bytes = bytesAfter - bytesBefore;
  }
  if (!built) return false;
  const DngDeviceImage &result = stage2.chain.current();
  const bool isFloat = result.storage_type == DngStorageType::kFloat32;
  const uint32_t pixelType = isFloat ? ttFloat : ttShort;
  output.Reset(host.Make_dng_image(result.bounds, result.planes, pixelType));
  dng_pixel_buffer pixels(result.bounds, 0, result.planes, pixelType, pcInterleaved, nullptr);
  std::vector<uint8_t> data(static_cast<size_t>(pixels.fRowStep) * result.bounds.H() *
                            pixels.fPixelSize);
  pixels.fData = data.data();
  const bool copied =
      isFloat ? dng_opcode_gpu_copy_to_host(result, reinterpret_cast<float *>(data.data()),
                                            pixels.fRowStep)
              : dng_opcode_gpu_copy_to_host(result, reinterpret_cast<uint16_t *>(data.data()),
                                            pixels.fRowStep);
  if (!copied) return false;
  output->Put(pixels);
  return true;
}

// Metadata-only output-extent probe.
//
// This is a deliberate PARTIAL duplicate of parseDngFile: it runs
// the same Parse/PostParse pair and stops one line short of
// negative->ReadStage1Image. That omission is the entire point — Stage 1 is the
// expensive step and the output extent does not depend on it, because
// computeOutputSize (dng_render_halide.cpp) reads only
// DefaultFinalWidth/Height, AspectRatio and the renderer's MaximumSize, all of
// which are populated by PostParse.
//
// The renderer setup below mirrors decodeStages (:1238-1241, :1248-1250) and
// reuses the SAME two sizing functions rather than re-deriving the rule. If a
// future change makes the extent depend on Stage-1 pixels, the probe and the
// decode will disagree and the probe/decode agreement check goes red — which is what it is for.
bool dng_pipeline_probe_output_size(const char *file_path, int32_t max_dim,
                                    DngPipelineResult &result) {
  result = DngPipelineResult{};
  if (!file_path || !file_path[0]) {
    result.error_code = kDngErrNullPath;
    return false;
  }
  // Shared lock, matching the decode: this reads process-scoped host/slot state
  // and must not run concurrently with warmup's exclusive section. Taken and
  // released here, NOT held across the decode that may follow — dng_decode_into_buffer
  // calls probe and decode in sequence, never nested, so a shared_lock waiting
  // on a queued writer can never deadlock against its own outer lock.
  std::shared_lock<std::shared_mutex> guard(pipelineSingleFlightMutex());
  try {
    DecodeSlotPool::Slot decodeSlot = decodeSlotPool().acquire();
    DecodeContext &decodeCtx = decodeSlot.context();
    // One thread: this parses a header. There is no area-task fan-out to feed.
    ConcurrentDngHost host(1);
    host.setDecodeContext(&decodeCtx);
    dng_file_stream stream(file_path);

    dng_info info;
    info.Parse(host, stream);
    info.PostParse(host);
    if (!info.IsValidDNG() || info.fMainIndex >= info.fIFDCount) {
      result.error_code = kDngErrParseFailed;
      return false;
    }

    AutoPtr<dng_negative> negative;
    negative.Reset(host.Make_dng_negative());
    negative->Parse(host, stream, info);
    negative->PostParse(host, stream, info);
    // NOTE: ReadStage1Image is deliberately NOT called. See the header comment.

    const dng_ifd &rawIFD = *info.fIFD[info.fMainIndex];
    const bool isBayer = rawIFD.fPhotometricInterpretation == piCFA;
    const int32_t effectiveMaxDim = effectiveMaxDimFor(isBayer, max_dim);

    dng_render renderer(host, *negative);
    renderer.SetMaximumSize(stage4MaximumSize(
        rawIFD.fImageWidth, rawIFD.fImageLength, effectiveMaxDim));
    renderer.SetFinalPixelType(ttByte);
    renderer.SetFinalSpace(dng_space_sRGB::Get());

    uint32_t w = rawIFD.fImageWidth;
    uint32_t h = rawIFD.fImageLength;
    dng_render_stage4_output_size(*negative, renderer, w, h);
    if (w == 0 || h == 0) {
      result.error_code = kDngErrProbeFailed;
      return false;
    }
    result.width = w;
    result.height = h;
    result.error_code = kDngSuccess;
    return true;
  } catch (const dng_exception &e) {
    result.error_code = e.ErrorCode();
    std::cerr << "[Probe] DNG exception: " << result.error_code << "\n";
    return false;
  } catch (const std::exception &e) {
    result.error_code = kDngErrStdException;
    std::cerr << "[Probe] Exception: " << e.what() << "\n";
    return false;
  } catch (...) {
    result.error_code = kDngErrUnknownException;
    std::cerr << "[Probe] Unknown exception\n";
    return false;
  }
}

bool dng_pipeline_decode_to_rgb(const char *file_path,
                                   DngPipelineResult &result) {
  // R2 sized decode: the old entry is a thin forward. max_dim 0 makes every
  // downstream cap resolve to the previous expression, so full-resolution
  // behaviour is unchanged by construction.
  return dng_pipeline_decode_to_rgb_sized(file_path, 0, result);
}

namespace {
// The shared decode body. `dst` is a PARAMETER, bound
// AFTER the reset below — that is the whole reason it is not a pre-set field on
// `result`.
//
// The reset a few lines down (formerly the first statement of
// dng_pipeline_decode_to_rgb_sized) would wipe any caller pointer that had been
// pre-set on the struct, SILENTLY, and the decode would then allocate from the
// RGBA pool while Dart believed it owned the buffer. Correct pixels, wrong
// owner — a failure mode no assertion catches except pointer identity. Passing
// the buffer as a parameter is immune to this reset and to any future reset
// either this function or decodeStages grows.
bool decodeToRgbSizedImpl(const char *file_path, int32_t max_dim,
                          uint8_t *dst, size_t dst_capacity,
                          DngPipelineResult &result,
                          int32_t exif_orientation,
                          int32_t output_format,
                          const Stage4DeviceFrameConsumer *device_frame_consumer) {
  // L-4: signal pending decode so warmup yields between sub-steps.  Counter
  // is incremented before the mutex lock so warmup (which checks the counter
  // after releasing the mutex between steps) detects this decode immediately.
  // RAII guard ensures decrement on all exit paths including exceptions.
  pendingDecodeCount().fetch_add(1, std::memory_order_release);
  struct PendingDecodeGuard {
    ~PendingDecodeGuard() {
      pendingDecodeCount().fetch_sub(1, std::memory_order_release);
    }
  } pendingGuard;

  // Mutex rework (2026-09-03): decodes hold the SHARED lock and overlap.
  // Warmup holds the EXCLUSIVE lock (all five sub-steps), which is what keeps
  // the invariant above true. Every item the exclusive decode lock used to
  // protect now has its own guard.
  std::shared_lock<std::shared_mutex> guard(pipelineSingleFlightMutex());
  result = DngPipelineResult{};          // unchanged reset, still first
  // ...and the caller-buffer binding happens AFTER it, every time, by
  // construction. Moving this above the reset, or reintroducing a pre-set
  // field, silently disables the whole caller-owned-buffer path — the
  // pointer-identity check on the DNG route goes red if these four lines are
  // deleted.
  if (dst) {
    result.rgba_ptr = dst;
    result.rgba_size = dst_capacity;
    result.rgba_caller_owned = true;
  }
  if (!file_path || !file_path[0]) {
    result.error_code = kDngErrNullPath;
    return false;
  }

  try {
    PipelineConfig config = PipelineConfig::loadFromEnv();
    // RGBA8 output on all platforms is unconditional now — the
    // config-gated rollback to RGB8 (and its DNG_FUSE_RGBA env override) no
    // longer exists.
    // L-11: GPU backend banner — once-per-process to avoid per-decode spam.
    {
      static std::once_flag backendBannerOnce;
      std::call_once(backendBannerOnce, [&]() {
        fprintf(stderr, "[Pipeline] GPU backend: %s (available=%s)\n",
                dng_halide_gpu_backend_name(),
                dng_halide_gpu_available() ? "yes" : "no");
      });
    }

    // W1-07 capability gate: fail-fast before any DNG parsing when GPU is
    // unavailable. RouteConfig has no SDK-CPU mode; the pipeline is
    // GPU-mandatory on all platforms. Log the rejection and return -6.
    if (!requireGpuBackend("decode")) {
      result.error_code = kDngErrGpuUnavailable;
      return false;
    }
    const uint32_t decodeThreads =
        config.threads.area_threads > 0 ? config.threads.area_threads
                                        : PipelineConfig::kDefaultAreaThreads;
    // Mutex rework: per-decode state container, now drawn
    // from the fixed slot pool instead of the stack. acquire() BLOCKS when N
    // decodes are already in flight — this is the admission control that makes
    // the worst-case footprint a stateable constant, since the FFI entry has
    // none of its own (dng_ffi_api.cpp is a plain synchronous call, so
    // concurrency is whatever the caller supplies).
    //
    // Ordering: acquired AFTER pendingDecodeCount().fetch_add above, so warmup
    // still sees this decode as pending while it waits for a slot; and at
    // function scope, so the RAII release runs on every exit path including
    // exceptions.
    //
    // The slot count comes from the host's configured lane width.
    DecodeSlotPool::Slot decodeSlot = decodeSlotPool().acquire();
    DecodeContext &decodeCtx = decodeSlot.context();
    // Counts THIS decode, not the pool's opinion of it.
    // Declared after the slot and before any decode work, so its lifetime is
    // exactly the body the bound is a claim about.
    DecodeBodyCensus decodeCensus(decodeCtx);
    ConcurrentDngHost host(decodeThreads);
    host.setDecodeContext(&decodeCtx);
    dng_file_stream stream(file_path);

    dng_info info;
    AutoPtr<dng_negative> negative;
    ParsedDngMetadata metadata;
    Clock::time_point decodeStart;
    if (!parseDngFile(host, stream, info, negative, metadata, decodeStart,
                      result)) {
      return false;
    }
    const bool ok =
        decodeStages(host, config, *negative, metadata, max_dim, decodeStart,
                     result, exif_orientation, output_format,
                     device_frame_consumer);
    // decodeStages now writes directly into result.rgba_ptr —
    // RGB8 output no longer exists, so there is nothing left to promote.
    return ok;
  } catch (const dng_exception &e) {
    result.error_code = e.ErrorCode();
    std::cerr << "[Pipeline] DNG exception: " << result.error_code << "\n";
    return false;
  // M-6: DngOl2DispatchError catch removed — dispatch failure is now handled
  // via halide_stage2_ol2_dispatch_failed() status-return in decodeStages().
  } catch (const std::exception &e) {
    result.error_code = kDngErrStdException;
    std::cerr << "[Pipeline] Exception: " << e.what() << "\n";
    return false;
  } catch (...) {
    result.error_code = kDngErrUnknownException;
    std::cerr << "[Pipeline] Unknown exception\n";
    return false;
  }
}
}  // namespace

// The pre-existing public entry forwards with nullptr, so its behaviour is
// unchanged BY CONSTRUCTION rather than by inspection — the same argument this
// codebase already makes for the legacy full-res entry forwarding to
// decodeAndProcessImpl with max_dim = 0 (dng_ffi_api.cpp:153-155), and for
// dng_pipeline_decode_to_rgb forwarding here with max_dim = 0.
bool dng_pipeline_decode_to_rgb_sized(const char *file_path, int32_t max_dim,
                                      DngPipelineResult &result) {
  return decodeToRgbSizedImpl(file_path, max_dim, nullptr, 0, result,
                              /*exif_orientation=*/1,
                              /*output_format=*/0,
                              /*device_frame_consumer=*/nullptr);
}

// The caller-owned-buffer sibling. Additive; the two entries share one
// body, so the caller-buffer path can never drift from the ordinary decode.
bool dng_pipeline_decode_to_rgb_into(const char *file_path, int32_t max_dim,
                                     uint8_t *dst, size_t dst_capacity,
                                     DngPipelineResult &result) {
  return decodeToRgbSizedImpl(file_path, max_dim, dst, dst_capacity, result,
                              /*exif_orientation=*/1,
                              /*output_format=*/0,
                              /*device_frame_consumer=*/nullptr);
}

// The oriented sibling.
// exif_orientation threads as an explicit argument all the way down —
// decodeToRgbSizedImpl -> decodeStages -> the three Stage4 dispatchers — and
// is never placed on PipelineConfig (that struct is env-loaded route/settings
// state; per-call data there invites a future cache bug).
bool dng_pipeline_decode_to_rgb_into_oriented(const char *file_path, int32_t max_dim,
                                              uint8_t *dst, size_t dst_capacity,
                                              int32_t exif_orientation,
                                              DngPipelineResult &result,
                                              int32_t output_format,
                                              const Stage4DeviceFrameConsumer
                                                  *device_frame_consumer) {
  return decodeToRgbSizedImpl(file_path, max_dim, dst, dst_capacity, result,
                              exif_orientation, output_format,
                              device_frame_consumer);
}
