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
#include <dng_linearization_info.h>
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
#include "dng_cfa_interpolation_table.h"
#include "dng_cfa_phase.h"
#include "dng_error_codes.h"  // W5: unified DngErrorCode enum
#include "dng_opcode_gpu.h"
#include "dng_linearize_gpu.h"
#include "dng_opcode_gpu_harness.h"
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
// Follows the DNG_STAGE1_TIMING lazy-cache pattern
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

// `pixelType` is the SDK Stage 3 pixel type: ttShort for a uint16 Stage 3,
// ttFloat for a float32 one.
AutoPtr<dng_image> allocStage3Image(dng_host &host, uint32_t width,
                                    uint32_t height, uint32_t planes, uint32_t pixelType) {
  dng_point size(static_cast<int32>(height), static_cast<int32>(width));
  return AutoPtr<dng_image>(
      host.Make_dng_image(dng_rect(size), planes, pixelType));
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

DecodeSlotPool &decodeSlotPool() {
  // DELIBERATELY LEAKED. A by-value function-local static would run the
  // contexts' destructors during static destruction, ordered only by
  // static-destruction rules relative to the Halide/Metal runtime's own
  // teardown, and no gate covers that exit path for the dylib-inside-a-host-app
  // case. Nothing observable depends on running these destructors: the OS
  // reclaims the mapping and the device at process exit.
  // The pool's waiting-or-running state drives the GPU allocation pool's
  // release when done (dng_halide_set_decode_active).
  static DecodeSlotPool *pool =
      new DecodeSlotPool(PipelineConfig::decodeSlotCount(), dng_halide_set_decode_active);
  return *pool;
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

// The one header parse of a decode (declared in dng_pipeline.h): the SDK
// dng_info and the parsed negative, plus the three facts every route reads.
// Made by parseDngHeader; the probe hands it to the decode that follows, and
// that decode consumes it (ReadStage1Image fills the negative, so a header
// serves exactly one decode).
struct DngParsedHeader {
  dng_info info;
  AutoPtr<dng_negative> negative;
  bool isBayer = false;
  uint32_t inputWidth = 0;
  uint32_t inputHeight = 0;
};

namespace {

// ScopedRgbaCheckout is DELETED. Its whole job was to return a
// pool-owned buffer on a failure path. With the pool gone, the Stage4 output is
// always the caller's buffer, which the library must never release on ANY path
// -- so there is nothing left to guard, and no guard is the correct shape. It
// is not replaced by a defensive no-op: a guard that guards nothing invites a
// future reader to give it something to do.

// True for a 2x2 three-colour Bayer CFA (dng_cfa_interpolation_table_is_bayer
// on the file's table): the one CFA the fused Bayer arms and the scaled
// Stage4 accept. Every "is this Bayer" decision outside the Stage 3 dispatch
// (which tests its own table) asks this.
bool negativeHasBayerCfa(const dng_negative &negative) {
  const dng_mosaic_info *mosaicInfo = negative.GetMosaicInfo();
  DngCfaInterpolationTable table;
  // A refused table is not Bayer; the Stage 3 dispatch reports the refusal.
  return mosaicInfo && dng_build_cfa_interpolation_table(*mosaicInfo, table, nullptr) &&
         dng_cfa_interpolation_table_is_bayer(table);
}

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
// Only a 2x2 three-colour Bayer CFA reaches the scaled Stage4 kernel. Non-CFA
// (lossy) input has no Stage3 image at all, and X-Trans or 4-colour CFAs have
// no scaled kernel, so a sized request degrades to full resolution here —
// once, at the routing point, rather than at each downstream SetMaximumSize.
// Loud by design: a silently cropped or silently full-size result is the
// failure mode this whole path exists to avoid.
//
// dng_pipeline_probe_output_size and decodeStages MUST both call this. A second
// copy of this rule is how a lossy DNG gets an under-sized caller buffer: the
// probe would predict a scaled extent, the decode would produce a full-size
// one, and the mismatch would surface as a refused decode at best.
int32_t effectiveMaxDimFor(const dng_negative &negative, int32_t maxDim) {
  if (maxDim > 0 && !negativeHasBayerCfa(negative)) {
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
  // DngParsedHeader); this also covers a device-handoff fallback re-entering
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

const char *storageTypeName(DngStorageType type) {
  switch (type) {
    case DngStorageType::kUint16:
      return "uint16";
    case DngStorageType::kUint32:
      return "uint32";
    case DngStorageType::kFloat32:
      return "float32";
  }
  return "unknown storage type";
}

const char *sdkPixelTypeName(uint32_t pixelType) {
  switch (pixelType) {
    case ttByte:
      return "ttByte (8-bit integer)";
    case ttShort:
      return "ttShort (16-bit integer)";
    case ttLong:
      return "ttLong (32-bit integer)";
    case ttFloat:
      return "ttFloat (floating point)";
    default:
      return "unknown SDK pixel type";
  }
}

// The Stage 3/4 entry: the kernels read a uint16 device Stage 2 with a
// non-zero pixel range (8/16-bit DNGs) or a float32 one (float and 32-bit
// integer DNGs, the SDK's ttFloat Stage 2). Any other storage stops here,
// loudly.
bool requireStage3Stage2Storage(const DngDeviceImage &stage2) {
  if (stage2.storage_type == DngStorageType::kFloat32) return true;
  if (stage2.storage_type == DngStorageType::kUint16 && stage2.pixel_range != 0) return true;
  std::cerr << "[Pipeline] Stage 3/4 entry refused: expected a uint16 Stage 2 with a non-zero "
               "pixel range or a float32 Stage 2, got "
            << storageTypeName(stage2.storage_type) << " (pixel range " << stage2.pixel_range
            << ") from a " << sdkPixelTypeName(stage2.source_pixel_type) << " DNG\n";
  return false;
}

// Stage3 of a Bayer negative, on the device. A sole WarpRectilinear in
// OpcodeList3 is fused into the demosaic kernel, or, when Stage 4 renders
// unscaled from the device, into the Stage-4 colour kernel (no Stage 3 is
// dispatched at all); any other OpcodeList3 runs on the GPU opcode chain
// seeded with the demosaic output. Owns the device allocation; the device
// Stage2 mosaic the kernels read belongs to the caller and outlives this.
struct BayerStage3OnDevice {
  DngStage3DeviceHandle *handle = nullptr;
  // The Stage2 mosaic on the device (2-D uint16 or float32), not owned.
  halide_buffer_t *mosaic = nullptr;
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

// `stage2` is the device Stage 2 (the caller keeps it alive until Stage 4 has
// read it).
bool dispatchBayerStage3(dng_host &host,
                         dng_negative &negative,
                         const DngDeviceImage &stage2,
                         BayerStage3OnDevice &stage3,
                         bool host_step_follows,
                         bool stage4_renders_unscaled) {
  if (!requireGpuBackend("Stage3") || !requireStage3Stage2Storage(stage2)) {
    return false;
  }
  // The SDK bilinear taps of the file's CFA (any rectangular pattern up to
  // 8x8 with 3 or 4 colour planes); the builder refuses every other CFA
  // (layout, plane count, pattern size) with expected and actual values.
  const dng_mosaic_info *mosaicInfo = negative.GetMosaicInfo();
  if (!mosaicInfo) {
    std::cerr << "[Pipeline] Stage3 refused: expected CFA mosaic info, got none\n";
    return false;
  }
  DngCfaInterpolationTable table;
  std::string tableError;
  if (!dng_build_cfa_interpolation_table(*mosaicInfo, table, &tableError)) {
    std::cerr << "[Pipeline] Stage3 refused: " << tableError << "\n";
    return false;
  }
  if (stage2.planes != 1) {
    std::cerr << "[Pipeline] Stage3 needs a 1-plane CFA Stage2, got " << stage2.planes
              << " planes\n";
    return false;
  }
  const uint32_t width = static_cast<uint32_t>(stage2.bounds.W());
  const uint32_t height = static_cast<uint32_t>(stage2.bounds.H());

  // The fused Bayer arms (demosaic + warp, warp inside Stage 4) know only a
  // 2x2 three-colour CFA with a red site; every other CFA takes the
  // table-driven demosaic and runs OpcodeList3 on the GPU opcode chain.
  const bool bayer = dng_cfa_interpolation_table_is_bayer(table);
  int cfaRedX = 0;
  int cfaRedY = 0;
  if (bayer && !resolveCfaPhase(negative, cfaRedX, cfaRedY)) {
    return false;
  }

  const dng_opcode_list &opcodeList3 = negative.OpcodeList3();
  WarpRectilinearParams warpParams;
  bool fuseWarp = false;
  if (bayer && !host_step_follows && opcodeList3.Count() == 1 &&
      opcodeList3.Entry(0).OpcodeID() == dngOpcode_WarpRectilinear) {
    fuseWarp = extractWarpRectilinearParams(
        static_cast<const dng_opcode_WarpRectilinear &>(opcodeList3.Entry(0)),
        negative, warpParams);
  }
  stage3.opcodes_pending = !fuseWarp && opcodeList3.Count() != 0;
  const bool stage3_stays_on_device = !host_step_follows;

  stage3.mosaic = stage2.buf;
  const halide_buffer_t *mosaic = stage3.mosaic;
  if (fuseWarp && stage3_stays_on_device && stage4_renders_unscaled) {
    // The warp is evaluated inside the Stage-4 colour kernel: the device
    // Stage 2 mosaic and the warp inputs, dispatch nothing here.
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
      mosaic, fuseWarp ? &warpParams : nullptr, &table, cfaRedX, cfaRedY,
      ceyx::raw_persistent_device_arena_for_current_lane(),
      stage3_stays_on_device);
  if (!stage3.handle) {
    std::cerr << "[Pipeline] Stage3 device dispatch failed\n";
    return false;
  }
  stage3.exclusivity_scope = std::make_unique<ScopedStage3Workspace>(
      stage3.handle, stage3WorkspaceOwner(host));
  // The Stage3 keeps the Stage 2 pixel type (the SDK's Stage 3 of a ttFloat
  // Stage 2 is ttFloat), so OpcodeList3 picks the matching opcode kernels.
  stage3.chain = std::make_unique<DngDeviceOpcodeChain>(DngDeviceImage{
      dng_stage3_device_buffer(stage3.handle),
      dng_rect(static_cast<int32>(height), static_cast<int32>(width)),
      static_cast<uint32_t>(table.planes), stage2.storage_type, stage2.pixel_range, stage2.source_pixel_type});
  return true;
}

// One device-to-host copy of the current device Stage3 into a new host SDK
// image, for the harness (dng_opcode_gpu_capture_pre_opcode3).
bool copyStage3ToHostImage(dng_host &host, BayerStage3OnDevice &stage3,
                           AutoPtr<dng_image> &image) {
  const DngDeviceImage &device = stage3.chain->current();
  const uint32_t width = static_cast<uint32_t>(device.buf->dim[0].extent);
  const uint32_t height = static_cast<uint32_t>(device.buf->dim[1].extent);

  const bool isFloat = device.storage_type == DngStorageType::kFloat32;
  const uint32_t pixelType = isFloat ? ttFloat : ttShort;
  image.Reset(allocStage3Image(host, width, height, device.planes, pixelType).Release());
  auto *simple = dynamic_cast<dng_simple_image *>(image.Get());
  if (!simple) return false;
  dng_pixel_buffer pixels;
  simple->GetPixelBuffer(pixels);
  if (pixels.fPixelType != pixelType ||
      pixels.fColStep != static_cast<int32>(device.planes) || pixels.fPlaneStep != 1 ||
      !pixels.fData) {
    return false;
  }
  dngRaceDelay();
  const bool copied =
      isFloat ? dng_opcode_gpu_copy_to_host(device, static_cast<float *>(pixels.fData),
                                            pixels.fRowStep)
              : dng_opcode_gpu_copy_to_host(device, static_cast<uint16_t *>(pixels.fData),
                                            pixels.fRowStep);
  if (!copied) {
    std::cerr << "[Pipeline] Stage3 device-to-host copy failed\n";
    return false;
  }
  return true;
}

// OpcodeList3 of a Bayer negative on the GPU opcode chain, when it was not
// fused into the dispatch. No host step: a step that fails is a decode error.
bool runOpcodeList3OnDevice(dng_host &host, dng_negative &negative,
                            BayerStage3OnDevice &stage3) {
  if (!stage3.opcodes_pending) return true;
  return dng_opcode_gpu_apply_list(host, negative, negative.OpcodeList3(), *stage3.chain);
}

// Harness only (the decode keeps no host Stage 2): one upload of the host
// Stage 2 the caller built with BuildStage2Image, as the device Stage 2 the
// Stage 3 kernels read.
bool uploadHostStage2(const dng_negative &negative, ceyx::DeviceSourceUpload &upload,
                      DngDeviceImage &stage2) {
  const dng_image *image = negative.Stage2Image();
  if (image == nullptr) {
    std::cerr << "[Pipeline] harness: expected a host Stage 2 (BuildStage2Image first), got none\n";
    return false;
  }
  stage2 = dng_opcode_gpu_upload_into(*image, upload,
                                      ceyx::raw_persistent_device_arena_for_current_lane());
  return stage2.buf != nullptr;
}

// The only place a DNG header is parsed (SDK info, then the negative). The
// probe and the decode both come through here; the decode skips it when the
// probe's DngParsedHeader is handed along.
bool parseDngHeader(ConcurrentDngHost &host,
                    dng_file_stream &stream,
                    DngParsedHeader &header,
                    DngPipelineResult &result) {
  header.info.Parse(host, stream);
  header.info.PostParse(host);
  if (!header.info.IsValidDNG() || header.info.fMainIndex >= header.info.fIFDCount) {
    result.error_code = kDngErrParseFailed;
    return false;
  }

  header.negative.Reset(host.Make_dng_negative());
  header.negative->Parse(host, stream, header.info);
  header.negative->PostParse(host, stream, header.info);

  const dng_ifd &rawIFD = *header.info.fIFD[header.info.fMainIndex];
  header.isBayer = rawIFD.fPhotometricInterpretation == piCFA;
  header.inputWidth = rawIFD.fImageWidth;
  header.inputHeight = rawIFD.fImageLength;
  return true;
}

// Every DNG builds its Stage 2 on the device (CeyxNegative::BuildStage2OnDevice)
// and reaches Stage4 through the device runner. Routes, all complete:
//   Bayer, OpcodeList3 a sole WarpRectilinear, unscaled: no Stage3; the
//     Stage4 colour kernel demosaics the mosaic and evaluates the warp
//     (dng_bayer_warp_fused_render).
//   Bayer, OpcodeList3 empty, or a sole WarpRectilinear scaled: Stage3 on the
//     device, Stage4 straight from that device buffer.
//   Bayer, any other OpcodeList3: Stage3 on the device, OpcodeList3 on the GPU
//     opcode chain, Stage4 from the chain's last buffer.
//   Non-Bayer: OpcodeList3 continues the device Stage 2 chain, Stage4 reads
//     the chain's last buffer.
// A float32 device Stage 2 (float and 32-bit integer DNGs) takes the same
// routes through the float32 kernels. No route copies Stage 2 or Stage3 to
// the host. A failure on any route is a decode error.
bool decodeStages(ConcurrentDngHost &host,
                  const PipelineConfig &config,
                  dng_negative &negative,
                  const DngParsedHeader &header,
                  int32_t maxDim,
                  const Clock::time_point &decodeStart,
                  DngPipelineResult &result,
                  int32_t exif_orientation,
                  int32_t output_format,
                  const Stage4DeviceFrameConsumer *device_frame_consumer) {
  const bool isBayer = header.isBayer;
  const uint32_t inputWidth = header.inputWidth;
  const uint32_t inputHeight = header.inputHeight;

  // R2 sized decode: only a 2x2 three-colour Bayer CFA reaches the scaled
  // Stage4 kernel; every other input degrades to full resolution
  // (effectiveMaxDimFor).
  const int32_t effectiveMaxDim = effectiveMaxDimFor(negative, maxDim);

  // Stage 2 on the device (one upload of the raw Stage 1, OpcodeList1,
  // linearize, OpcodeList2); the host builds no Stage 2. Declared before every
  // Stage 3/4 reader, so it outlives them.
  DeviceStage2 stage2;
  {
    auto *ceyxNegative = dynamic_cast<CeyxNegative *>(&negative);
    if (ceyxNegative == nullptr) {
      std::cerr << "[Pipeline] Stage2 expected a negative from "
                   "ConcurrentDngHost::Make_dng_negative, got a plain dng_negative\n";
      result.error_code = kDngErrOpcodeListGpuFailed;
      return false;
    }
    const auto stage2Start = Clock::now();
    double stage1UploadMs = 0.0;
    if (!ceyxNegative->BuildStage2OnDevice(host, stage2,
                                           pipelineVerbose() ? &stage1UploadMs : nullptr)) {
      result.error_code = kDngErrOpcodeListGpuFailed;
      return false;
    }
    if (pipelineVerbose()) {
      std::cerr << "[Pipeline] Stage1 upload: " << stage1UploadMs << " ms\n";
      // Timing only: wait for the device so the time covers the Stage 2 kernels.
      const int syncRc = halide_device_sync(nullptr, stage2.chain.current().buf);
      std::cerr << "[Pipeline] Stage2 on device: "
                << std::chrono::duration<double, std::milli>(Clock::now() - stage2Start).count()
                << " ms (device sync rc=" << syncRc << ")\n";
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

  bool stage4Ok = false;
  if (isBayer) {
    BayerStage3OnDevice stage3;
    // Stage 4 renders the crop 1:1 (the unscaled kernels; no fused scaled
    // kernel exists).
    if (!dispatchBayerStage3(host, negative, stage2.chain.current(), stage3,
                             /*host_step_follows=*/false,
                             dng_render_stage4_renders_unscaled(negative, renderer))) {
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    // The Stage 4 colour kernels are 3-channel; a 4-colour CFA would render
    // wrong colours with no error.
    if (stage3.chain && stage3.chain->current().planes != 3) {
      std::cerr << "[Pipeline] Stage3 has " << stage3.chain->current().planes
                << " colour planes; the 4-channel Stage 4 is not implemented\n";
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    if (!runOpcodeList3OnDevice(host, negative, stage3)) {
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    if (stage3.stage4_source.exact_warp != nullptr) {
      // The device Stage 2 mosaic is complete from here on (same race window).
      dngRaceDelay();
      stage4Ok = render_stage4_halide_from_device_buffer(
          host, negative, renderer, stage3.mosaic,
          dng_opcode_gpu_stage4_source_scale(stage2.chain.current()), config, result.rgba_ptr,
          result.rgba_size,
          result.width, result.height, exif_orientation, output_format,
          device_frame_consumer, &stage3.stage4_source);
    } else {
      // The Stage3 device buffer is complete from here on; this is the window
      // in which a second decode writing it would corrupt this decode.
      dngRaceDelay();
      stage4Ok = render_stage4_halide_from_device_buffer(
          host, negative, renderer, stage3.chain->current().buf,
          dng_opcode_gpu_stage4_source_scale(stage3.chain->current()), config, result.rgba_ptr,
          result.rgba_size,
          result.width, result.height, exif_orientation, output_format,
          device_frame_consumer);
    }
  } else {
    // OpcodeList3 continues the device Stage 2 chain; Stage 4 reads its last
    // buffer.
    DngDeviceOpcodeChain &chain = stage2.chain;
    if (!requireStage3Stage2Storage(chain.current())) {
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    if (chain.current().planes < 3) {
      std::cerr << "[Pipeline] Stage2 image planes=" << chain.current().planes
                << " (expected >= 3 planes before OpcodeList3 and Stage 4)\n";
      result.error_code = kDngErrStage3Failed;
      return false;
    }
    const float srcScale = dng_opcode_gpu_stage4_source_scale(chain.current());
    const bool ol3Ok =
        dng_opcode_gpu_apply_list(host, negative, negative.OpcodeList3(), chain);
    stage4Ok = ol3Ok &&
               render_stage4_halide_from_device_buffer(
                   host, negative, renderer, chain.current().buf, srcScale, config,
                   result.rgba_ptr, result.rgba_size, result.width, result.height,
                   exif_orientation, output_format, device_frame_consumer);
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
// pool); without this lock a warmup invoked from idle could race a concurrent
// decode and corrupt those shared resources.  Function-local static guarantees thread-safe init.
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
  // RGGB: the fused demosaic + warp kernel's table (planes 0 red, 1 green, 2 blue).
  static const uint8_t kRggbPlanePerSite[4] = {0, 1, 1, 2};
  DngCfaInterpolationTable rggb;
  std::string tableError;
  if (!dng_build_cfa_interpolation_table_from_pattern(2, 2, kRggbPlanePerSite, 3, rggb, &tableError)) {
    std::cerr << "[Pipeline] prewarm RGGB table refused: " << tableError << "\n";
    ceyx::gpu_host_memory_free(scratch.host);
    return;
  }
  DngStage3DeviceHandle *stage3 = dng_stage3_device_dispatch(
      device_mosaic, &identity, &rggb, /*red_x=*/0, /*red_y=*/0,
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
  ceyx::DeviceSourceUpload stage2Upload;
  BayerStage3OnDevice stage3;
  DngDeviceImage stage2;
  return uploadHostStage2(negative, stage2Upload, stage2) &&
         dispatchBayerStage3(host, negative, stage2, stage3,
                             /*host_step_follows=*/true,
                             /*stage4_renders_unscaled=*/false) &&
         copyStage3ToHostImage(host, stage3, image);
}

// Harness (dng_opcode_gpu_harness.h): the device Stage 2 (with OpcodeList2),
// downloaded once.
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

namespace {

// The device buffers the steps of `list` would hold if they ran on `image`
// (dng_opcode_gpu_device_buffer_sizes): adds their chain images to
// `chainImages` and appends their other buffers to `sizes`. Every step is
// sized on the list's input image (a step that shrinks the image only
// over-counts the later ones). False when a size function refuses a step.
bool opcodeListDeviceBuffers(dng_host &host, dng_negative &negative, uint32_t listNumber,
                             dng_opcode_list &list, const DngDeviceImage &image, uint32_t &chainImages,
                             std::vector<uint64_t> &sizes) {
  for (uint32_t i = 0; i < list.Count(); ++i) {
    uint32_t stepChainImages = 0;
    if (!dng_opcode_gpu_device_buffer_sizes(host, negative, list.Entry(i), image,
                                            stepChainImages, sizes)) {
      std::cerr << "[Probe] OpcodeList" << listNumber << " step " << i
                << " device buffer sizes refused (message above)\n";
      return false;
    }
    chainImages += stepChainImages;
  }
  return true;
}

// One opcode list of the raw IFD, parsed as the SDK's ReadStage1Image parses
// it (dng_negative.cpp), which the probe skips.
void parseOpcodeList(dng_host &host, dng_stream &stream, uint32_t count, uint64_t offset,
                     dng_opcode_list &list) {
  if (count != 0) list.Parse(host, stream, count, offset);
}

// What a decode of this file holds on the device besides the fixed pixel
// buffers (device memory admission, ceyx::DecodeSampleLayout): the Stage 1
// extent, the opcode steps' chain images (each live until its chain ends) and
// the table sizes from each table's own builder: the Stage 4 render
// parameters, the linearize tables, every opcode step's tables and, for a
// Bayer file whose OpcodeList3 is a sole WarpRectilinear fused into the
// demosaic, the exact warp inputs. Each opcode list is sized on the image it
// runs on: OpcodeList1 on the Stage 1 upload, OpcodeList2 on the linearized
// active area, OpcodeList3 on the Bayer Stage 3 (3 planes) or on the 3-plane
// Stage 2. False with a stderr message when a size function refuses the file.
bool probeDeviceBuffers(dng_host &host, dng_stream &stream, dng_negative &negative,
                        const dng_render &renderer, const dng_ifd &rawIFD, bool isBayer,
                        DngPipelineResult &result) {
  result.stage1_width = rawIFD.fImageWidth;
  result.stage1_height = rawIFD.fImageLength;
  std::vector<uint64_t> &sizes = result.table_buffer_sizes;
  if (!dng_render_params_device_buffer_sizes(host, negative, renderer, sizes)) {
    std::cerr << "[Probe] Stage 4 parameter table sizes refused (message above)\n";
    return false;
  }
  // A negative without parsed linearization tags gets the SDK's default info
  // at Stage 2 (NeedLinearizationInfo); its tables are sized the same way.
  const dng_linearization_info defaultInfo;
  const dng_linearization_info *parsedInfo = negative.GetLinearizationInfo();
  const dng_linearization_info &info = parsedInfo != nullptr ? *parsedInfo : defaultInfo;
  if (!dng_linearize_gpu_device_buffer_sizes(host, info, rawIFD.PixelType(),
                                             rawIFD.fSamplesPerPixel, sizes)) {
    std::cerr << "[Probe] linearize table sizes refused (message above)\n";
    return false;
  }
  dng_opcode_list opcodeList1(1), opcodeList2(2), opcodeList3(3);
  parseOpcodeList(host, stream, rawIFD.fOpcodeList1Count, rawIFD.fOpcodeList1Offset, opcodeList1);
  parseOpcodeList(host, stream, rawIFD.fOpcodeList2Count, rawIFD.fOpcodeList2Offset, opcodeList2);
  parseOpcodeList(host, stream, rawIFD.fOpcodeList3Count, rawIFD.fOpcodeList3Offset, opcodeList3);

  // OpcodeList1 runs on the Stage 1 upload (dng_opcode_gpu_upload_into).
  DngDeviceImage stage1;
  stage1.bounds = dng_rect(static_cast<int32>(rawIFD.fImageLength),
                           static_cast<int32>(rawIFD.fImageWidth));
  stage1.planes = rawIFD.fSamplesPerPixel;
  stage1.source_pixel_type = rawIFD.PixelType();
  if (!dng_opcode_gpu_storage_of(stage1.source_pixel_type, stage1.storage_type)) {
    std::cerr << "[Probe] expected pixel type ttByte, ttShort, ttLong or ttFloat, got "
              << stage1.source_pixel_type << "\n";
    return false;
  }
  uint32_t sampleChainImages = 0;
  if (!opcodeListDeviceBuffers(host, negative, 1, opcodeList1, stage1, sampleChainImages, sizes)) {
    return false;
  }
  // OpcodeList2 runs on the linearize output (dng_linearize_gpu_apply): the
  // active area at origin 0, float32 for a float32 Stage 2, else 16-bit.
  const dng_rect active =
      info.fActiveArea.IsEmpty() ? stage1.bounds : info.fActiveArea & stage1.bounds;
  DngDeviceImage stage2 = stage1;
  stage2.bounds = dng_rect(active.H(), active.W());
  stage2.source_pixel_type = result.stage2_is_float32 ? ttFloat : ttShort;
  stage2.storage_type = result.stage2_is_float32 ? DngStorageType::kFloat32 : DngStorageType::kUint16;
  if (!opcodeListDeviceBuffers(host, negative, 2, opcodeList2, stage2, sampleChainImages, sizes)) {
    return false;
  }
  bool warpFused = false;
  // Only a Bayer CFA fuses the warp into the demosaic (dispatchBayerStage3).
  if (negativeHasBayerCfa(negative) && opcodeList3.Count() == 1 &&
      opcodeList3.Entry(0).OpcodeID() == dngOpcode_WarpRectilinear) {
    WarpRectilinearParams warpParams;
    warpFused = extractWarpRectilinearParams(
        static_cast<const dng_opcode_WarpRectilinear &>(opcodeList3.Entry(0)), negative, warpParams);
    // The warp runs on the Stage 3 image: the active area, origin 0.
    if (warpFused) exactWarpDeviceBufferSizes(stage2.bounds, warpParams, sizes);
  }
  // OpcodeList3 runs on the Bayer Stage 3 chain (3 planes of the Stage 2
  // storage) or continues the 3-plane Stage 2 chain; a fused warp runs inside
  // the demosaic and adds no step.
  uint32_t stage3ChainImages = 0;
  if (isBayer) {
    DngDeviceImage stage3 = stage2;
    stage3.planes = 3;
    if (!warpFused &&
        !opcodeListDeviceBuffers(host, negative, 3, opcodeList3, stage3, stage3ChainImages, sizes)) {
      return false;
    }
  } else if (!opcodeListDeviceBuffers(host, negative, 3, opcodeList3, stage2, sampleChainImages,
                                      sizes)) {
    return false;
  }
  result.opcode_sample_buffers = sampleChainImages;
  result.opcode_stage3_buffers = stage3ChainImages;
  return true;
}

}  // namespace

// Metadata-only output-extent probe.
//
// This runs parseDngHeader (the Parse/PostParse pair) and stops short of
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
                                    DngPipelineResult &result,
                                    std::shared_ptr<DngParsedHeader> *parsed_header) {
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

    const std::shared_ptr<DngParsedHeader> header =
        std::make_shared<DngParsedHeader>();
    if (!parseDngHeader(host, stream, *header, result)) {
      return false;
    }
    dng_info &info = header->info;
    dng_negative *negative = header->negative.Get();
    // NOTE: ReadStage1Image is deliberately NOT called. See the header comment.

    const dng_ifd &rawIFD = *info.fIFD[info.fMainIndex];
    const bool isBayer = header->isBayer;
    const int32_t effectiveMaxDim = effectiveMaxDimFor(*negative, max_dim);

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
    result.stage2_is_float32 = dng_pixel_type_has_float32_stage2(rawIFD.PixelType());
    result.samples_per_pixel = rawIFD.fSamplesPerPixel;
    if (!probeDeviceBuffers(host, stream, *negative, renderer, rawIFD, isBayer, result)) {
      result.error_code = kDngErrProbeFailed;
      return false;
    }
    result.error_code = kDngSuccess;
    if (parsed_header != nullptr) {
      *parsed_header = header;
    }
    return true;
  } catch (const dng_exception &e) {
    result.error_code = e.ErrorCode();
    std::cerr << "[Probe] DNG exception: " << result.error_code << " file " << file_path << "\n";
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

namespace {
// The shared decode body. `dst` is a PARAMETER, bound
// AFTER the reset below — that is the whole reason it is not a pre-set field on
// `result`.
//
// The reset a few lines down (formerly the first statement of
// dng_pipeline_decode_to_rgb_into) would wipe any caller pointer that had been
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
                          const Stage4DeviceFrameConsumer *device_frame_consumer,
                          std::shared_ptr<DngParsedHeader> parsed_header) {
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

    if (!parsed_header) {
      // The probe of this file makes the header; a decode without one is a
      // caller bug, reported instead of parsing a second time.
      std::cerr << "[Pipeline] decode of " << file_path
                << ": expected the probe's parsed header, got none\n";
      result.error_code = kDngErrParseFailed;
      return false;
    }
    const Clock::time_point decodeStart = Clock::now();
    parsed_header->negative->ReadStage1Image(host, stream, parsed_header->info);
    const GpuPhaseGate::Permit gpuPhase = gpuPhaseGate().acquire();
    const bool ok =
        decodeStages(host, config, *parsed_header->negative, *parsed_header, max_dim, decodeStart,
                     result, exif_orientation, output_format,
                     device_frame_consumer);
    // decodeStages now writes directly into result.rgba_ptr —
    // RGB8 output no longer exists, so there is nothing left to promote.
    return ok;
  } catch (const dng_exception &e) {
    result.error_code = e.ErrorCode();
    std::cerr << "[Pipeline] DNG exception: " << result.error_code << " file " << file_path << "\n";
    return false;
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

// The caller-owned-buffer sibling. Additive; the two entries share one
// body, so the caller-buffer path can never drift from the ordinary decode.
bool dng_pipeline_decode_to_rgb_into(const char *file_path, int32_t max_dim,
                                     uint8_t *dst, size_t dst_capacity,
                                     DngPipelineResult &result,
                                     std::shared_ptr<DngParsedHeader> parsed_header) {
  return decodeToRgbSizedImpl(file_path, max_dim, dst, dst_capacity, result,
                              /*exif_orientation=*/1,
                              /*output_format=*/0,
                              /*device_frame_consumer=*/nullptr,
                              std::move(parsed_header));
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
                                                  *device_frame_consumer,
                                              std::shared_ptr<DngParsedHeader>
                                                  parsed_header) {
  return decodeToRgbSizedImpl(file_path, max_dim, dst, dst_capacity, result,
                              exif_orientation, output_format,
                              device_frame_consumer, std::move(parsed_header));
}
