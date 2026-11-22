// render_parameter_upload_cache.h — per-lane cache of Stage4 render parameter
// buffers, on every GPU backend (Metal, Vulkan).
//
// WHY: Stage4 builds twelve tiny parameter buffers per decode
// (in dng_render_halide.cpp) and marks every one host-dirty.
// Each host-dirty buffer costs one device allocation plus one
// synchronous host->device transfer (Metal: a commit+wait on the thread's
// sticky queue; Vulkan: a staging copy with a fence wait) — the
// "~12 tiny param uploads per image" this cache exists to
// remove. Ten of the twelve are byte-identical across every decode of the same
// camera, so they only ever need to be uploaded once per lane.
//
// MECHANISM: one cache per decode lane, holding for each of the twelve buffers
// the retained host copy of the last uploaded bytes, the cached device
// allocation and its byte length. A caller hands over the freshly built host
// bytes; the cache binds (or answers with) the device buffer, having copied the
// bytes into it only when they actually changed.
//
// RESIDENCY: the buffers have the kConstant role
// (raw_persistent_device_arena.h). Unified arm: host-visible memory, filled
// by memcpy. Discrete arm: device-only memory, filled by one device copy from
// a host-visible staging allocation that is released right after.
//
// KEY IS CONTENT, NOT INTENT: the comparison is a 64-bit FNV-1a
// digest used purely as a fast reject, followed by a memcmp against the
// retained host copy. Deriving the key from the built bytes rather than from
// caller intent (camera model, settings struct) means a builder change, a
// profile change or an SDK constant change all invalidate automatically; an
// intent-derived key would serve stale uploads and produce wrong colours with
// no failing test.
//
// LANE SCOPE: the cache is per lane, keyed on the
// lane identifier the arena publishes
// (raw_persistent_device_arena_current_lane_identifier(), which on Apple is
// value-identical to the reinterpret_cast<uintptr_t>(pthread_self()) that
// dng_metal_context.cpp uses for the sticky queue key; see that function's own
// comment for the Windows branch), so cache identity,
// arena identity and queue identity cannot disagree by construction. A lane is
// single-threaded, so the per-lane cache itself needs no synchronisation; only
// the lane map does, and that lock is never held across GPU work.
//
// WRITE-ONCE DEVICE BUFFERS: a cached device buffer
// is written exactly once — between its allocation and its first use — and is
// NEVER rewritten. Every cache miss allocates a fresh buffer and drops this
// cache's reference to the previous one. The hazard this removes is real and
// failure-path only: on Metal a Stage4 that returns failure has committed its
// command buffer WITHOUT waiting for completion, so that command buffer may
// still be reading the parameter buffers when the next decode on the same lane
// misses. Rewriting in place would race the GPU; allocating fresh cannot,
// because a committed Metal command buffer retains every resource it
// references until it completes, so the release only drops OUR reference.
// (Every Halide Vulkan entry point waits for its own work, so Vulkan has no
// such window.) Cost is bounded: misses are rare by design
// (ten of the twelve buffers are byte-identical across decodes) and
// each parameter buffer is tiny.
// A miss destroys the previous device buffer at once, even while an earlier
// bind of a Stage 2 chain still wraps it. That is safe only because every
// bind's dispatch completes (Vulkan waits; Metal retains) before the next bind
// of the same identity on the same lane; a bind held across a later bind of
// its identity would break it.
//
// NULLPTR IS ALWAYS LEGAL: render_parameter_cache_for_current_lane() returns
// nullptr when no GPU device exists, or on allocation failure. Every call
// site must then take today's behaviour verbatim (construct,
// set_host_dirty(), let Halide upload).

#ifndef RENDER_PARAMETER_UPLOAD_CACHE_H
#define RENDER_PARAMETER_UPLOAD_CACHE_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "raw_persistent_device_arena.h"

namespace ceyx {

// Lane identity. This is an alias of the arena's
// RawDecodeLaneIdentifier and the accessor below simply forwards to
// raw_persistent_device_arena_current_lane_identifier(): one derivation, one definition, no chance of divergence.
using RenderParameterLaneIdentifier = RawDecodeLaneIdentifier;

RenderParameterLaneIdentifier render_parameter_cache_current_lane_identifier();

// The cached parameter buffers, in a fixed order: the twelve Stage4 parameter
// buffers, then the three Stage 2 linearize tables (dng_linearize_gpu.cpp)
// and the four exact-warp inputs (dng_warp_halide.cpp), which are rebuilt
// with the same bytes every decode of the same file as well. The index a
// caller passes to bind_parameter_buffer() is the buffer's
// identity: it must be stable across decodes, because it is what makes "the
// previous bytes of THIS buffer" well defined.
enum class RenderParameterBufferIdentity : size_t {
  kExposureRamp = 0,
  kToneCurve = 1,
  kEncodeGamma = 2,
  kCameraWhite = 3,
  kCameraToRgb = 4,
  kRgbToFinal = 5,
  kHueSaturationTable = 6,
  kHueSaturationEncode = 7,
  kHueSaturationDecode = 8,
  kLookTable = 9,
  kLookEncode = 10,
  kLookDecode = 11,
  kLinearizeBlackRows = 12,
  kLinearizeBlackPattern = 13,
  kLinearizeScaleTable = 14,
  kExactWarpTileBounds = 15,
  kExactWarpParams = 16,
  kExactWarpRowTerms = 17,
  kExactWarpColumnTerms = 18,
};

// The Stage4 subset (kExposureRamp .. kLookDecode): the buffers one Stage4
// call binds.
constexpr size_t kStage4ParameterBufferCount =
    static_cast<size_t>(RenderParameterBufferIdentity::kLookDecode) + 1;
// Every identity: the cache's entry count.
constexpr size_t kCachedParameterBufferCount =
    static_cast<size_t>(RenderParameterBufferIdentity::kExactWarpColumnTerms) + 1;

class RenderParameterUploadCache {
 public:
  RenderParameterUploadCache() = default;
  ~RenderParameterUploadCache();

  RenderParameterUploadCache(const RenderParameterUploadCache &) = delete;
  RenderParameterUploadCache &operator=(const RenderParameterUploadCache &) =
      delete;

  // THE entry point, every backend. Makes the device side of `buffer` a cached
  // device buffer holding `byte_length` bytes identical to `host_bytes`,
  // uploading only when the bytes differ from what this lane last uploaded for
  // this identity — or when the byte length changed, which guards a resized
  // table. `buffer` must have no device memory and must be exactly
  // `byte_length` bytes. On true the buffer is bound and current (host_dirty
  // cleared); the caller detaches it with gpu_device_allocation_detach (never
  // halide_device_free) before the buffer dies. On false `buffer` is
  // untouched and the caller takes today's path for it. A false answer never
  // leaves the cache in a state claiming the bytes are resident.
  //
  // Increments render_parameter_uploads_performed() on a miss and
  // render_parameter_cache_hits() on a hit. Both counters are process-wide on
  // purpose: a "zero uploads" reading produced by code that never ran is
  // distinguishable from one produced by twelve cache hits.
  bool bind_parameter_buffer(RenderParameterBufferIdentity buffer_identity,
                             const void *host_bytes, size_t byte_length,
                             halide_buffer_t *buffer);

  // Releases every cached device buffer and the retained host copies. Called
  // from the same teardown path that frees a lane's other device resources.
  void reset_for_lane_teardown();

 private:
  struct CachedParameterBuffer {
    // Empty or one device allocation. Written exactly once, immediately after
    // allocation — see WRITE-ONCE DEVICE BUFFERS in the file header. A miss
    // replaces it; it never rewrites the buffer it holds.
    GpuDeviceAllocation allocation;
    size_t byte_length = 0;             // bytes currently valid, 0 = empty
    uint64_t content_digest = 0;        // FNV-1a over those bytes
    std::vector<unsigned char> retained_host_copy;
  };

  // The current allocation for these bytes (hit, or miss filled now), or
  // nullptr when no device buffer could be provided.
  const GpuDeviceAllocation *current_allocation(
      RenderParameterBufferIdentity buffer_identity, const void *host_bytes,
      size_t byte_length);

  CachedParameterBuffer entries_[kCachedParameterBufferCount];
};

// The calling lane's cache, created on first use. nullptr is always a legal
// answer — see the header comment.
//
// LIFETIME = THREAD LIFETIME: when the thread exits, the arena's thread-exit
// hook (raw_persistent_device_arena_register_current_thread, called here)
// takes the cache out of the lane map with render_parameter_cache_detach_lane
// into the arena's retired list. A new lane adopts a retired cache before
// creating one; what is left is released by the idle shrink or device
// teardown — never inside the thread-exit destructor. That release only drops
// our reference: the thread's decodes have all returned
// (a Vulkan entry point waits for its own GPU work; a committed Metal command
// buffer retains its buffers until it completes).
RenderParameterUploadCache *render_parameter_cache_for_current_lane();

// Removes `lane`'s cache from the lane map and hands it to the caller (nullptr:
// none). For the arena's thread-exit hook only; does no GPU work.
RenderParameterUploadCache *render_parameter_cache_detach_lane(
    RenderParameterLaneIdentifier lane);

// Counters. The gate reads the first; the
// second exists so "0 uploads" cannot be produced by instrumentation that never
// executed.
CEYX_FFI_EXPORT uint64_t render_parameter_uploads_performed();
CEYX_FFI_EXPORT uint64_t render_parameter_cache_hits();

// Test/reset entry: tears down every lane's cache, for a clean measurement
// baseline. Safe to call with no lanes alive.
void render_parameter_cache_release_all_lanes();

}  // namespace ceyx

#endif  // RENDER_PARAMETER_UPLOAD_CACHE_H
