// render_parameter_upload_cache.cpp — see
// native/include/render_parameter_upload_cache.h for the design.
//
// PLATFORM SHAPE: one implementation for every GPU backend. Device buffers come
// from the arena's allocation adapter (gpu_device_allocation_create in
// raw_persistent_device_arena.cpp), the only per-API code; binding and the
// discrete-arm staging copy use the backend-neutral Halide device API.

#include "render_parameter_upload_cache.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_map>

#include "HalideRuntime.h"
#include "dng_halide_device.h"
#include "gpu_transfer_counters.h"
#include "raw_persistent_device_arena.h"

namespace ceyx {
namespace {

// Process-wide counters. They are read by the debug probe from an arbitrary
// thread, so they are atomic even though each lane only increments its own.
std::atomic<uint64_t> g_uploads_performed{0};
std::atomic<uint64_t> g_cache_hits{0};

// 64-bit FNV-1a. Used ONLY as a fast reject in front of the memcmp — the
// authoritative comparison is the memcmp, so a digest collision costs one
// unnecessary memcmp and can never serve stale bytes.
uint64_t fnv1a_64_digest(const unsigned char *bytes, size_t byte_length) {
  uint64_t hash = 1469598103934665603ULL;
  for (size_t i = 0; i < byte_length; ++i) {
    hash ^= static_cast<uint64_t>(bytes[i]);
    hash *= 1099511628211ULL;
  }
  return hash;
}

// A one-dimensional uint8 view of `byte_length` bytes with no host memory, so
// halide_buffer_copy takes its device-to-device path.
struct DeviceByteView {
  halide_dimension_t dimension;
  halide_buffer_t buffer{};
  explicit DeviceByteView(size_t byte_length)
      : dimension(0, static_cast<int32_t>(byte_length), 1) {
    buffer.type = halide_type_t(halide_type_uint, 8);
    buffer.dimensions = 1;
    buffer.dim = &dimension;
  }
};

// Fills a fresh device-only allocation from `bytes` through a host-visible
// staging allocation and one device copy. The staging allocation is released
// on return: a Vulkan copy has completed by then, and a committed Metal blit
// retains its buffers until it completes.
bool fill_device_only_allocation(const unsigned char *bytes, size_t byte_length,
                                 const GpuDeviceAllocation &device_allocation) {
  GpuDeviceAllocation staging;
  if (!gpu_device_allocation_create(byte_length, true, &staging)) return false;
  std::memcpy(staging.host, bytes, byte_length);
  gpu_transfer_note(GpuTransferKind::kCpuCopy, byte_length);
  if (gpu_device_allocation_flush_host_writes(staging, byte_length) != 0) {
    gpu_device_allocation_release(&staging);
    return false;
  }

  DeviceByteView source(byte_length);
  DeviceByteView destination(byte_length);
  bool copied = false;
  if (gpu_device_allocation_wrap(&source.buffer, staging) == 0) {
    if (gpu_device_allocation_wrap(&destination.buffer, device_allocation) == 0) {
      copied = raw_device_arena_copy(&source.buffer, &destination.buffer) == 0;
      gpu_device_allocation_detach(&destination.buffer);
    }
    gpu_device_allocation_detach(&source.buffer);
  }
  gpu_device_allocation_release(&staging);
  return copied;
}

}  // namespace

RenderParameterLaneIdentifier render_parameter_cache_current_lane_identifier() {
  // The lane identifier comes from the arena's single definition, so cache
  // identity, arena identity and sticky-queue identity are the same number by
  // construction.
  return raw_persistent_device_arena_current_lane_identifier();
}

uint64_t render_parameter_uploads_performed() {
  return g_uploads_performed.load(std::memory_order_relaxed);
}

uint64_t render_parameter_cache_hits() {
  return g_cache_hits.load(std::memory_order_relaxed);
}

namespace {

// INTENTIONALLY LEAKED: GPU teardown runs from static destructors, after a
// function-local static mutex in this TU would already have been destroyed.
std::mutex &lane_map_lock() {
  static std::mutex *lock = new std::mutex();
  return *lock;
}

// The map itself is leaked for the static-destruction-order reason above. A
// lane's cache leaves the map when its thread exits
// (render_parameter_cache_detach_lane, called by the arena's thread-exit hook),
// so a recycled thread identifier gets a fresh cache.
std::unordered_map<RenderParameterLaneIdentifier,
                   RenderParameterUploadCache *> &lane_map() {
  static auto *map =
      new std::unordered_map<RenderParameterLaneIdentifier,
                             RenderParameterUploadCache *>();
  return *map;
}

}  // namespace

RenderParameterUploadCache::~RenderParameterUploadCache() {
  reset_for_lane_teardown();
}

void RenderParameterUploadCache::reset_for_lane_teardown() {
  for (size_t i = 0; i < kCachedParameterBufferCount; ++i) {
    gpu_device_allocation_release(&entries_[i].allocation);
    entries_[i].byte_length = 0;
    entries_[i].content_digest = 0;
    entries_[i].retained_host_copy.clear();
    entries_[i].retained_host_copy.shrink_to_fit();
  }
}

const GpuDeviceAllocation *RenderParameterUploadCache::current_allocation(
    RenderParameterBufferIdentity buffer_identity, const void *host_bytes,
    size_t byte_length) {
  const size_t index = static_cast<size_t>(buffer_identity);
  if (index >= kCachedParameterBufferCount || !host_bytes || byte_length == 0) {
    return nullptr;
  }

  CachedParameterBuffer &entry = entries_[index];
  const unsigned char *incoming =
      static_cast<const unsigned char *>(host_bytes);
  const bool host_visible = gpu_buffer_role_is_host_visible(GpuBufferRole::kConstant);

  // Fast reject on the digest, authoritative decision on the memcmp against the
  // retained host copy. The retained copy is what makes this safe across
  // decodes: the caller's RenderParams local goes out of scope between them,
  // so comparing against the caller's pointer would be a use-after-free, and
  // comparing against device memory would trust bytes the GPU may never have
  // received. An entry of the other visibility (the memory-model override
  // changed) misses.
  //
  // A HIT HANDS BACK A BUFFER THE GPU MAY STILL BE READING, and that is fine:
  // the hit path writes nothing. Only the miss path below writes, and it writes
  // only into a buffer allocated in that same miss.
  if (entry.allocation.buffer != 0 && entry.allocation.host_visible == host_visible &&
      entry.byte_length == byte_length && entry.retained_host_copy.size() == byte_length) {
    const uint64_t incoming_digest = fnv1a_64_digest(incoming, byte_length);
    if (incoming_digest == entry.content_digest &&
        std::memcmp(entry.retained_host_copy.data(), incoming, byte_length) == 0) {
      g_cache_hits.fetch_add(1, std::memory_order_relaxed);
      return &entry.allocation;
    }
  }

  // MISS — ALWAYS A FRESH BUFFER, NEVER AN IN-PLACE REWRITE (see WRITE-ONCE
  // DEVICE BUFFERS in render_parameter_upload_cache.h).
  GpuDeviceAllocation replacement;
  if (!gpu_device_allocation_create(byte_length, host_visible, &replacement)) {
    // No device buffer: leave the entry exactly as it was rather than
    // half-updated, and let the caller take today's upload path.
    return nullptr;
  }
  if (host_visible) {
    std::memcpy(replacement.host, incoming, byte_length);
    gpu_transfer_note(GpuTransferKind::kCpuCopy, byte_length);
    if (gpu_device_allocation_flush_host_writes(replacement, byte_length) != 0) {
      gpu_device_allocation_release(&replacement);
      return nullptr;
    }
  } else if (!fill_device_only_allocation(incoming, byte_length, replacement)) {
    // Same rule: the entry keeps its previous, still-valid contents, and the
    // buffer we could not populate is released rather than published.
    gpu_device_allocation_release(&replacement);
    return nullptr;
  }

  // Publish only after the bytes are in place, so a caller can never observe a
  // buffer that the entry's digest/host copy does not describe.
  gpu_device_allocation_release(&entry.allocation);
  entry.allocation = replacement;
  entry.byte_length = byte_length;
  entry.content_digest = fnv1a_64_digest(incoming, byte_length);
  entry.retained_host_copy.assign(incoming, incoming + byte_length);

  g_uploads_performed.fetch_add(1, std::memory_order_relaxed);
  return &entry.allocation;
}

bool RenderParameterUploadCache::bind_parameter_buffer(
    RenderParameterBufferIdentity buffer_identity, const void *host_bytes,
    size_t byte_length, halide_buffer_t *buffer) {
  if (buffer == nullptr || buffer->device != 0 || buffer->size_in_bytes() != byte_length) {
    return false;
  }
  const GpuDeviceAllocation *allocation =
      current_allocation(buffer_identity, host_bytes, byte_length);
  if (allocation == nullptr || gpu_device_allocation_wrap(buffer, *allocation) != 0) {
    return false;
  }
  // The wrap IS the upload: the device side already holds these bytes.
  buffer->set_host_dirty(false);
  return true;
}

RenderParameterUploadCache *render_parameter_cache_for_current_lane() {
  // No GPU device means no cache; nullptr is a legal answer everywhere.
  // Selection creates the device when absent, for the same first-decode reason
  // as raw_persistent_device_arena_for_current_lane().
  if (!dng_halide_select_gpu_device()) return nullptr;
  raw_persistent_device_arena_register_current_thread();

  const RenderParameterLaneIdentifier lane =
      render_parameter_cache_current_lane_identifier();

  // The lock covers map lookup and insertion only, and is released before the
  // caller does any GPU work. The returned cache is touched only by its own
  // lane, so it needs no lock of its own.
  std::lock_guard<std::mutex> guard(lane_map_lock());
  auto &map = lane_map();
  auto found = map.find(lane);
  if (found != map.end()) return found->second;

  // A retired cache (its thread exited) first; its entries are content-keyed,
  // so the new lane reuses only bytes that memcmp-match. LOCK ORDER: this
  // map's lock, then the arena's lane map lock; the arena never takes this
  // lock while holding its own (its thread-exit hook takes them one after the
  // other).
  RenderParameterUploadCache *created =
      raw_persistent_device_arena_take_retired_render_parameter_cache(lane);
  if (created == nullptr) created = new (std::nothrow) RenderParameterUploadCache();
  if (!created) return nullptr;
  map[lane] = created;
  return created;
}

RenderParameterUploadCache *render_parameter_cache_detach_lane(
    RenderParameterLaneIdentifier lane) {
  std::lock_guard<std::mutex> guard(lane_map_lock());
  auto &map = lane_map();
  auto found = map.find(lane);
  if (found == map.end()) return nullptr;
  RenderParameterUploadCache *cache = found->second;
  map.erase(found);
  return cache;
}

void render_parameter_cache_release_all_lanes() {
  std::lock_guard<std::mutex> guard(lane_map_lock());
  auto &map = lane_map();
  for (auto &entry : map) {
    delete entry.second;
  }
  map.clear();
}

}  // namespace ceyx
