// raw_persistent_device_arena.h — per-lane persistent device regions for
// every decode route, on every GPU backend (Metal, Vulkan).
//
// WHY: every decode implicitly device-mallocs and device-frees the same
// buffers — the mosaic source, the interleaved RGB Stage3
// intermediate, the RGBA8 destination and their scratch partners. The arena
// holds those device regions per decode lane for the process lifetime, so
// a steady-state decode performs zero new device allocations. That delta is
// exactly what the allocation-count gate measures, through
// raw_persistent_device_arena_allocation_count() below.
//
// RESIDENCY ROLES: each region has one fixed GpuBufferRole
// (raw_device_arena_region_role). The role and the capability record's
// unified_memory answer choose the allocation, the same way on every backend:
//   kUpload     host-visible on both arms. The CPU writes it; a unified GPU
//               reads it in place; a discrete GPU copies it into
//               kUploadDeviceRegion with raw_device_arena_copy.
//   kDeviceOnly device-only on both arms (Metal Private, Vulkan DEVICE_LOCAL).
//   kReadback   host-visible on the unified arm, device-only on the discrete
//               arm (one raw_device_arena_copy into the caller's slot).
//   kConstant   same rule as kReadback (render parameter tables, see
//               render_parameter_upload_cache.h).
// A device-only allocation has no CPU address, and the Halide Metal runtime
// copies host<->device with memcpy through the buffer's CPU address. So a
// device-only region binds only to a halide_buffer_t whose host is nullptr;
// bind_region refuses any other buffer before allocating.
//
// LANE SCOPE: one arena per lane, keyed
// on the calling thread's identity — on Apple that is bit-for-bit
// reinterpret_cast<uintptr_t>(pthread_self()), the same derivation
// dng_metal_context.cpp uses for the sticky Metal queue key, and the same one
// the render-parameter cache already uses (it calls this module). On Windows
// the key is GetCurrentThreadId() instead, because clang-cl has no pthread at
// all; that branch never coexists with Metal, so the invariant it would have to
// preserve does not apply there. Because the queue is bound to
// the thread and never rebound, keying the arena on the thread makes
// arena-to-queue a 1:1 correspondence BY CONSTRUCTION rather than by review: a
// region can never be written by a kernel on one queue while being read by a
// copy on another. A lane is single-threaded, so the arena itself needs no
// synchronisation; only the lane map does, and that lock is never held across
// GPU work.
//
// REUSE SAFETY DEPENDS ON A BLOCKING STAGE4: reusing a
// region for frame N+1 before frame N's command buffer completes would corrupt
// frame N. Today that handshake exists implicitly — the shared Stage4 call
// blocks until the GPU command completes (in raw_gpu_pipeline.cpp), so one
// decode per lane is fully retired before the next begins. ANY future change
// that makes Stage4 non-blocking invalidates arena reuse and must add an
// explicit completion handshake here.
//
// SIZING IS ACTUAL-SIZE, NOT WORST-CASE (user ruling): a region is allocated at its first bind, at exactly the byte count
// that bind needs. A later, larger frame reallocates THAT region of THAT lane
// only, counted in raw_persistent_device_arena_growth_reallocation_count() and
// never in the allocation count, so a growth event stays visible instead of
// hiding inside the allocation count's headline number. Worst-case sizing was
// rejected because 12 bytes/pixel/lane is ~5.9GB resident at eight lanes on a
// 61 MP frame.
//
// LIFETIME: the lane count is a budget published by
// dng_decode_resize_slots; nothing is pre-allocated, because a thread identity
// does not exist before the thread runs. A lane above a shrunken width releases
// its own regions at the start of its next decode. A lane ends with its thread:
// a thread-exit hook (raw_persistent_device_arena_register_current_thread)
// takes the lane out of the registry and frees its lane index for the next
// thread. The arena, regions still allocated, goes to a retired list: the next
// new lane adopts it instead of allocating, so arenas never outnumber the peak
// live lanes. The idle shrink and device teardown release what is left; the
// thread-exit destructor itself makes no GPU call. The registry (map plus mutex) is deliberately leaked at
// teardown, exactly as decodeSlotPool() (dng_pipeline.cpp:236-247) and
// dng_metal_context.cpp's pool_lock()/bindings()/queues() already are: running
// arena destructors at static-destruction time would issue GPU release calls
// with no defined ordering against Halide's own device release, which
// arrives from atexit or ceyx_native_release_gpu. Instead the lanes are
// released explicitly before that device release on both paths
// (dng_halide_release_device and the exit handler registered at device
// selection, dng_halide_device.cpp).
//
// NULLPTR IS ALWAYS LEGAL: raw_persistent_device_arena_for_current_lane()
// returns nullptr when no GPU device exists, when the lane ceiling is exceeded
// and on any allocation failure. Every call site must then take today's path
// verbatim; a refused lane and an unavailable binding are logged and counted
// (raw_persistent_device_arena_lane_denied_count,
// raw_persistent_device_arena_binding_unavailable_count). AN ARENA FAILURE IS NEVER A DECODE FAILURE;
// kRawErrAllocationFailed keeps its existing meaning (a caller-destination
// problem) and is not repurposed here.
//
// DETACH, NEVER DEVICE-FREE (invariant I-D): release goes through
// halide_device_detach_native, which drops the binding and leaves the device
// buffer alive. halide_device_free on a wrapped buffer would destroy the arena
// region. Likewise no set_min / translate on a wrapped buffer (invariant I-C):
// those trigger device_deallocate.

#ifndef RAW_PERSISTENT_DEVICE_ARENA_H
#define RAW_PERSISTENT_DEVICE_ARENA_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "ceyx_ffi_export.h"

struct halide_buffer_t;

namespace ceyx {

// Lane identity. On POSIX targets it is the object representation of
// pthread_self(), which for Apple's pointer-typed pthread_t is the exact value
// dng_metal_context.cpp derives for its sticky-queue key
// (reinterpret_cast<uintptr_t>(pthread_self())); on Windows it is
// GetCurrentThreadId(). See the derivation's comment in
// src/pipeline/raw_persistent_device_arena.cpp.
using RawDecodeLaneIdentifier = uintptr_t;

RawDecodeLaneIdentifier raw_persistent_device_arena_current_lane_identifier();

// The device regions, one per buffer a decode would otherwise allocate.
enum class RawDeviceArenaRegion {
  kSourceMosaicRegion = 0,             // mosaic source, pixels * element size
  kStageThreeInterleavedRgbRegion = 1,  // Stage3 interleaved x3, pixels * 3 * element size
  kDestinationRgba8Region = 2,         // uint8 interleaved x4, pixels * 4
  kUploadDeviceRegion = 3,             // device copy of the source (discrete arm)
  kStageThreePingPongRegion = 4,       // second Stage3 buffer (standalone warp)
};

constexpr size_t kRawDeviceArenaRegionCount = 5;

// Residency role of a GPU-visible buffer. See RESIDENCY ROLES above.
enum class GpuBufferRole { kUpload, kDeviceOnly, kReadback, kConstant };

// Fixed table: source = kUpload, destination = kReadback, every other region
// = kDeviceOnly.
GpuBufferRole raw_device_arena_region_role(RawDeviceArenaRegion region);

// True when buffers of `role` get host-visible memory under the current
// capability record (gpu_capability_record().unified_memory).
bool gpu_buffer_role_is_host_visible(GpuBufferRole role);

// One device allocation, made through the backend's own API: Metal
// newBufferWithLength:options: (Shared or Private), Vulkan vkCreateBuffer +
// vkAllocateMemory (HOST_VISIBLE with HOST_CACHED preferred, or DEVICE_LOCAL).
// This is the only per-API code of the arena, the parameter cache and (Vulkan)
// the GPU-visible pool slots.
//
// HOST MEMORY MODEL, the same on every backend: host-visible memory is CPU
// cached wherever the device offers a cached type, so CPU reads of decoded
// pixels run at plain-memory speed. Cached memory need not be coherent with
// the GPU, so every CPU/GPU handoff on host-visible memory calls one of:
//   gpu_device_allocation_flush_host_writes      CPU wrote, GPU reads or
//                                                writes next;
//   gpu_device_allocation_invalidate_host_cache  GPU wrote (work retired),
//                                                CPU reads next.
// Both are no-ops on coherent memory (Metal shared storage; a Vulkan type
// with HOST_COHERENT).
struct GpuDeviceAllocation {
  uint64_t buffer = 0;      // id<MTLBuffer> | VkBuffer; 0 = none
  uint64_t memory = 0;      // VkDeviceMemory | 0
  void *host = nullptr;     // CPU address when host-visible, else nullptr
  size_t byte_count = 0;
  bool host_visible = false;
  // Vulkan host-visible only: false when the memory type lacks HOST_COHERENT.
  bool host_coherent = true;
  uint64_t memory_offset = 0;      // where `host` lies in the VkDeviceMemory
  uint64_t memory_byte_count = 0;  // the VkDeviceMemory's allocationSize
};

// Allocates `byte_count` bytes on the process GPU device. Returns false, with
// `out` untouched, when no device exists or the backend refuses.
// `host_alignment` (host-visible only; 0 = none) makes `out->host` a multiple
// of it; the backend refuses when it cannot.
bool gpu_device_allocation_create(size_t byte_count, bool host_visible,
                                  GpuDeviceAllocation *out, size_t host_alignment = 0);
// Frees the allocation (no-op on an empty one) and resets it. The caller
// guarantees no queued GPU work still uses it, or (Metal) relies on a
// committed command buffer retaining the buffer.
void gpu_device_allocation_release(GpuDeviceAllocation *allocation);
// Host-memory handoffs (HOST MEMORY MODEL above) over the first `byte_count`
// bytes from `allocation.host`. 0 on success (always on coherent memory),
// else the backend's error code (VkResult).
int gpu_device_allocation_flush_host_writes(const GpuDeviceAllocation &allocation,
                                            size_t byte_count);
int gpu_device_allocation_invalidate_host_cache(const GpuDeviceAllocation &allocation,
                                                size_t byte_count);
// Makes `allocation` the device side of `halide_buffer` (device must be 0).
// 0 on success; on failure `halide_buffer` is left untouched.
int gpu_device_allocation_wrap(halide_buffer_t *halide_buffer,
                               const GpuDeviceAllocation &allocation);
// Drops a wrap made by gpu_device_allocation_wrap. Never frees.
void gpu_device_allocation_detach(halide_buffer_t *halide_buffer);

// Device-to-device copy of `source` into `destination` through
// halide_buffer_copy (Metal blit, Vulkan vkCmdCopyBuffer), counted by residency
// as one GpuTransferKind of destination's size (host-visible -> device-only is
// kHostToDevice, device-only -> host-visible kDeviceToHost, else
// kDeviceToDevice). Both buffers must
// already have device memory of the same backend, and `source` must not be
// host-dirty. Returns the Halide error code (0 = copied). On Metal the copy is
// committed without waiting; later work on the same thread is ordered after it.
int raw_device_arena_copy(halide_buffer_t *source, halide_buffer_t *destination);

// Lane ceiling. Deliberately the same constant the slot machinery caps on
// (PipelineConfig::kAbsoluteMaxDecodeSlots); asserted equal in the
// implementation so the two cannot drift apart silently.
constexpr size_t kRawDeviceArenaMaximumLaneCount = 16;

// Apple Silicon page size. Region sizes are rounded up to it, and the host
// pool aligns its slots to it (ceyx_decode_into.h).
constexpr size_t kRawDeviceArenaAlignmentBytes = 16384;

// The per-lane owner of the device regions. Touched only by its own lane,
// so it carries no lock of its own.
class CEYX_FFI_EXPORT RawPersistentDeviceArena {
 public:
  // The lane identifier is carried only so the pre-registered log lines can
  // name the lane even when the release is driven from another thread by
  // raw_persistent_device_arena_release_all_lanes().
  explicit RawPersistentDeviceArena(RawDecodeLaneIdentifier lane_identifier = 0);
  ~RawPersistentDeviceArena();

  // Hands a retired arena (its thread exited, no live binding) to a new lane,
  // with its regions still allocated. Called under the lane map lock only.
  void adopt_lane(RawDecodeLaneIdentifier lane_identifier) { lane_identifier_ = lane_identifier; }
  RawDecodeLaneIdentifier lane_identifier() const { return lane_identifier_; }

  RawPersistentDeviceArena(const RawPersistentDeviceArena &) = delete;
  RawPersistentDeviceArena &operator=(const RawPersistentDeviceArena &) = delete;

  // Wraps the region's device buffer onto `halide_buffer` via
  // halide_device_wrap_native, growing (reallocating) the region first when
  // `required_byte_count` exceeds its current size. Returns false on any
  // failure with `halide_buffer` left untouched, in which case the caller
  // proceeds with the un-wrapped buffer exactly as today. A region whose role
  // is device-only under the current capability record refuses a buffer with
  // a non-null host pointer (see RESIDENCY ROLES).
  bool bind_region(halide_buffer_t *halide_buffer, RawDeviceArenaRegion region,
                   size_t required_byte_count);

  // OPCODE CHAIN SLOTS: the device buffers of every GPU opcode chain
  // (DngDeviceOpcodeChain::allocate: the linearize output, every opcode
  // output and opcode scratch buffer). A chain keeps each of its buffers live
  // until the chain ends, one chain can hold several at once (the
  // FixBadPixelsList rectangle pass keeps four), and two chains can be live
  // in one decode (the device Stage 2 chain while the Bayer Stage 3 chain runs
  // OpcodeList3). So the chain region is a list of slots, each its own
  // allocation bound to at most one buffer: a bind takes the lowest unbound
  // slot (appending one when all are bound), detach_region frees it. A slot
  // never aliases another slot, a fixed region or the Stage 2 seed upload. A
  // decode binds its chain buffers in a fixed order, so a repeated decode of
  // the same file finds every slot already at its size: zero new allocations.
  // Sizing, counters, logging and release are the fixed regions' own
  // (actual-size growth, release_all_regions). Residency role kReadback: a
  // chain buffer is read back by the harness and the host-source Stage 4
  // selector through halide_buffer_copy. Returns false with `halide_buffer`
  // untouched when the buffer already has device memory, has a host pointer,
  // or the allocation or wrap fails; there is no unavailable latch.
  bool bind_opcode_chain_slot(halide_buffer_t *halide_buffer, size_t required_byte_count);

  // halide_device_detach_native; NEVER halide_device_free. Covers the fixed
  // regions and the opcode chain slots.
  void detach_region(halide_buffer_t *halide_buffer);

  // Read-side counterpart of bind_region, for
  // callers that need to memcpy into the region's CPU-visible memory BEFORE
  // constructing a halide_buffer_t over it -- bind_region only ever writes a
  // halide_buffer's `device` field, never `host`, so there is no way to reach
  // the region's own memory through it.
  // Same grow-on-demand and failure semantics as bind_region: allocates the
  // region on first use, reallocates (grows) it when `required_byte_count`
  // exceeds its current size -- counted in the SAME allocation/growth
  // counters bind_region uses, so the allocation count and its growth accounting see one
  // consistent history regardless of which entry point touched a region --
  // and returns nullptr on any failure, in which case the caller proceeds
  // with today's path exactly as a false bind_region() return would mean
  // (an arena failure is never a decode failure). Never allocates
  // or grows for a required_byte_count of 0. Returns nullptr without
  // allocating when the region's role is device-only under the current
  // capability record.
  void *ensure_region_host_pointer(RawDeviceArenaRegion region,
                                   size_t required_byte_count);

  // CPU writes to the first `byte_count` bytes of the region's host memory
  // become visible to the device (gpu_device_allocation_flush_host_writes).
  // Call after writing through ensure_region_host_pointer and before GPU work
  // reads the region. 0 on success, else the backend's error code.
  int flush_region_host_writes(RawDeviceArenaRegion region, size_t byte_count);

  // True when `halide_buffer` is currently bound to one of this arena's
  // regions. This is what lets the split-build explicit free at
  // dng_render_halide.cpp:1682-1684 decide mechanically rather than from a flag
  // the caller has to remember to pass.
  bool owns_buffer(const halide_buffer_t *halide_buffer) const;

  // Detaches any live binding and releases every region. Called when a
  // lane is marked surplus by a lane-width shrink and from
  // raw_persistent_device_arena_release_all_lanes().
  void release_all_regions();

  // Currently held device bytes across this lane's regions.
  uint64_t resident_device_bytes() const;

  // True when at least one region is currently wrapped onto a caller's
  // halide_buffer_t (R2 N1). Read cross-thread, without the lane map lock, by
  // raw_persistent_device_arena_release_all_lanes() to refuse a mid-decode
  // release rather than dangling a live RawDeviceArenaRegionBinding; kept
  // atomic for exactly that reason even though the owning lane never needs
  // synchronisation to read or write its own bindings.
  bool has_live_binding() const;

 private:
  struct ArenaRegionStorage {
    GpuDeviceAllocation allocation;  // empty until first use
    halide_buffer_t *bound_halide_buffer = nullptr;  // at most one, see §3.3
    bool unavailable = false;  // a prior allocation failed; stop retrying
  };

  // Makes `region` hold at least `required_byte_count` bytes of the given
  // visibility, (re)allocating as needed. False latches `unavailable`.
  bool ensure_region_allocation(RawDeviceArenaRegion region,
                                size_t required_byte_count, bool host_visible);
  // The allocation step of ensure_region_allocation for one storage (fixed
  // region or chain slot), named `storage_name` in the log lines. No latch.
  bool ensure_storage_allocation(ArenaRegionStorage &storage, const char *storage_name,
                                 size_t required_byte_count, bool host_visible);
  // Drops the region's binding, if any (detach, never free).
  void drop_region_binding(ArenaRegionStorage &storage);
  // Releases the storage's allocation, if any (after dropping its binding).
  void release_storage(ArenaRegionStorage &storage, const char *storage_name);

  ArenaRegionStorage regions_[kRawDeviceArenaRegionCount];
  // See bind_opcode_chain_slot. Only ever grows in count; released slots keep
  // their entry with an empty allocation.
  std::vector<ArenaRegionStorage> opcode_chain_slots_;
  RawDecodeLaneIdentifier lane_identifier_ = 0;
  // Count of regions with a non-null bound_halide_buffer. Updated only by the
  // owning lane (bind_region/detach_region/release_all_regions), read
  // cross-thread by has_live_binding(); see that method's comment.
  std::atomic<int> live_binding_count_{0};
};

// The calling lane's arena, created on first use. nullptr is ALWAYS a legal
// answer and every call site must then take today's path (see header comment).
CEYX_FFI_EXPORT RawPersistentDeviceArena *raw_persistent_device_arena_for_current_lane();

// RAII wrapper over bind_region/detach_region, so an early return inside a
// decode branch cannot leak a binding. Constructing
// it with a null arena is legal and yields a binding that reports false.
class CEYX_FFI_EXPORT RawDeviceArenaRegionBinding {
 public:
  RawDeviceArenaRegionBinding(RawPersistentDeviceArena *arena,
                              halide_buffer_t *halide_buffer,
                              RawDeviceArenaRegion region,
                              size_t required_byte_count);
  ~RawDeviceArenaRegionBinding();

  RawDeviceArenaRegionBinding(const RawDeviceArenaRegionBinding &) = delete;
  RawDeviceArenaRegionBinding &operator=(const RawDeviceArenaRegionBinding &) =
      delete;

  // Whether the binding succeeded. False means the caller must use the buffer
  // exactly as it would today.
  explicit operator bool() const { return bound_; }

 private:
  RawPersistentDeviceArena *arena_ = nullptr;
  halide_buffer_t *halide_buffer_ = nullptr;
  bool bound_ = false;
};

// Records the lane-count budget. Called from dng_decode_resize_slots
// (pipeline/dng_pipeline.cpp:432), the single funnel for lane-width changes.
// Nothing is pre-allocated; on a shrink, lanes above the new width are marked
// for release at their own next quiescent point. Cannot fail.
void raw_persistent_device_arena_configure_lane_count(size_t lane_count);

// Test/reset entry: detaches and releases everything reachable, for a clean
// warmup baseline. Safe to call with no lanes alive.
CEYX_FFI_EXPORT void raw_persistent_device_arena_release_all_lanes();

// Arms the calling thread's exit hook (once per thread; see LIFETIME above).
// Called by raw_persistent_device_arena_for_current_lane() and
// render_parameter_cache_for_current_lane() after device selection.
void raw_persistent_device_arena_register_current_thread();

// A render-parameter cache whose thread exited, for a new lane to adopt
// (nullptr: none retired). Called by render_parameter_cache_for_current_lane()
// only, with its own lane map lock held.
class RenderParameterUploadCache;
RenderParameterUploadCache *raw_persistent_device_arena_take_retired_render_parameter_cache(
    RawDecodeLaneIdentifier lane_identifier);

// What one shrink pass did. Reported rather than logged-only because the Dart
// idle path logs the byte figure and the gate asserts on the lane
// counts.
struct RawArenaShrinkOutcome {
  size_t lanes_released = 0;
  size_t lanes_refused = 0;  // live binding at check time
  uint64_t bytes_released = 0;
};

// IDLE RELEASE.
// Releases the device regions of every lane in excess of `floor`, so a process
// that has gone quiet hands its arena bytes back instead of holding a full
// lane-width of Stage-3 intermediates until exit.
//
// (a) FLOOR SEMANTICS: lanes in excess of the floor count — i.e. lanes whose
//     `lane_index >= floor` — are candidates. Lanes below it are NEVER
//     touched, whatever they hold. `lane_index` is fixed while the lane lives
//     (an exited thread's index goes to the next new lane), so the same live
//     lanes are deterministically the candidates on every call. Lanes whose
//     threads exited are released whatever the floor and counted in
//     lanes_released and bytes_released.
// (b) `floor == 0` is legal and releases every quiescent lane.
// (c) A call made when the number of lanes holding regions is already <= floor
//     is a NO-OP RETURNING ALL ZEROS — that is SUCCESS, not failure. Callers
//     must not treat a zero outcome as an error.
// (d) Live lanes are never destroyed here, only their regions released: no map
//     entry is erased, so `lane_index` stays fixed. Residency is reported by
//     raw_persistent_device_arena_resident_lane_count() below, which counts
//     arenas actually holding bytes.
// (e) THE CALLER MUST GUARANTEE DECODE QUIESCENCE. The per-lane
//     has_live_binding() check below is a BACKSTOP that refuses an obviously
//     busy lane; it is not a lock and cannot exclude a binding that starts
//     after it reads. The only real clock is the pool's own quiescence window.
// (f) Lanes below the floor keep their regions resident and untouched; there
//     is no purgeable state.
CEYX_FFI_EXPORT RawArenaShrinkOutcome raw_persistent_device_arena_shrink_to_lane_floor(
    size_t floor);

// The free-function raw_persistent_device_arena_owns_buffer() (a lock-held
// scan across every lane's arena) does not exist: it would itself be a
// cross-lane data race. Use
// RawPersistentDeviceArena::owns_buffer() on the lane-local arena instead.

// Counters. All process-wide totals since process start.
//
// THE ALLOCATION COUNTER: total device allocations the arena has made, INCLUDING
// warmup. The gate judges the delta across N post-warmup decodes being 0.
uint64_t raw_persistent_device_arena_allocation_count();

// Device allocations caused by a frame exceeding an existing region. Counted
// separately and NEVER folded into the allocation count, so a growth event is
// visible rather than hidden inside the allocation count's headline number.
uint64_t raw_persistent_device_arena_growth_reallocation_count();

// Successful bind_region calls. A run where this is 0 while the arena is
// nominally enabled is the "arena silently not used" failure; the gate
// must assert it is non-zero, otherwise a build with the arena disabled passes
// trivially.
uint64_t raw_persistent_device_arena_binding_count();

// Currently held device bytes across every live lane.
uint64_t raw_persistent_device_arena_resident_device_bytes();

size_t raw_persistent_device_arena_live_lane_count();

// Lane requests refused (over the lane budget, or a surplus lane): each such
// decode took the Halide upload instead of the arena. Each refusal kind also
// logs one event=lane_budget_exceeded / event=surplus_lane line per thread.
uint64_t raw_persistent_device_arena_lane_denied_count();

// Bindings an existing arena could not give (the caller used the buffer
// without the arena). Logs one event=binding_unavailable line per thread per
// region.
uint64_t raw_persistent_device_arena_binding_unavailable_count();

// --- Idle-release counters -----------------------------------------------
// Process-wide totals since process start, in the same shape as the five
// above. They exist so a shrink that quietly did nothing is distinguishable
// from one that had nothing to do: a call count that moves with zero lanes
// released and zero refused is the degenerate case (c), while a call count
// that never moves means the idle path is not wired at all.

uint64_t raw_persistent_device_arena_shrink_call_count();
uint64_t raw_persistent_device_arena_shrink_lanes_released();
uint64_t raw_persistent_device_arena_shrink_lanes_refused();
uint64_t raw_persistent_device_arena_shrink_bytes_released();

// Lanes that currently hold at least one region with device bytes. DERIVED on
// each call by walking the lane map under its lock — deliberately not cached,
// because a cached copy is one more thing that can drift from the truth, and
// this is read once per measurement, never per decode. Distinct from
// live_lane_count(), which counts lanes that EXIST; after a shrink the two
// differ, and that difference is precisely what the shrink accomplished.
size_t raw_persistent_device_arena_resident_lane_count();

}  // namespace ceyx

#endif  // RAW_PERSISTENT_DEVICE_ARENA_H
