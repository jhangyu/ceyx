// device_source_upload.h — a decoder frame onto the GPU, the same way on every
// backend and for every route (DNG mosaic, DNG Stage 1 seed, RAW planes).
//
// stage() copies the frame once into the lane's upload region (host-visible on
// both arms; that memcpy is the route's one CPU copy). upload() then makes it
// readable by the kernels: a unified device reads the upload region in place;
// a discrete device reads a device-only copy (kUploadDeviceRegion) made with
// one device copy. With no lane arena, or a region the arena cannot supply,
// Halide uploads the view itself ("an arena failure is never a decode
// failure", raw_persistent_device_arena.h).
//
// The element type is uint16 unless stage() is given another one (the DNG
// Stage 1 seed is uint32 or float32 for 32-bit integer and float DNGs).
// stage_widened() is stage() for 8-bit data: the staging copy widens each
// byte to uint16 (values unchanged, 0..255).
//
// Owning mode (DeviceSourceMemory::kOwned): the same steps on memory the
// upload allocates and owns instead of the lane's regions, for an upload that
// may run while a route holds the lane's upload region (the OpcodeList3 and
// harness uploads, dng_opcode_gpu_upload). stage() copies the frame once into
// an owned host-visible allocation; upload() lets a unified device read it in
// place and gives a discrete device an owned device-only copy (one device
// copy). Both buffers have host == nullptr, so nothing keeps a pointer to the
// caller's memory; an allocation failure fails the upload. The allocations
// are released with the object (after their buffers are detached).
#ifndef CEYX_DEVICE_SOURCE_UPLOAD_H
#define CEYX_DEVICE_SOURCE_UPLOAD_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "HalideBuffer.h"
#include "dng_halide_device.h"
#include "gpu_capability.h"
#include "gpu_transfer_counters.h"
#include "raw_persistent_device_arena.h"

namespace ceyx {

// The one 8-bit -> 16-bit widening: `rows` rows of `row_elements` bytes, rows
// `src_row_stride_bytes` apart, into dense rows of `row_elements` uint16
// values (each value unchanged, 0..255). Used by every upload of an 8-bit
// image (DeviceSourceUpload::stage_widened, in both memory modes).
inline void widen_bytes_to_uint16(const uint8_t* src, size_t src_row_stride_bytes,
                                  size_t row_elements, size_t rows, uint16_t* dst) {
    for (size_t row = 0; row < rows; ++row) {
        const uint8_t* src_row = src + row * src_row_stride_bytes;
        uint16_t* dst_row = dst + row * row_elements;
        for (size_t i = 0; i < row_elements; ++i) dst_row[i] = src_row[i];
    }
}

// Where a DeviceSourceUpload's memory comes from (see the header comment).
enum class DeviceSourceMemory { kLaneRegion, kOwned };

// One device allocation owned by a DeviceSourceUpload (owning mode), wrapped
// onto at most one buffer. Declared after that buffer, so it detaches the
// wrap before the buffer is destroyed, then releases the allocation (never
// halide_device_free, raw_persistent_device_arena.h invariant I-D).
struct DeviceSourceOwnedAllocation {
    GpuDeviceAllocation allocation;
    halide_buffer_t* wrapped = nullptr;

    DeviceSourceOwnedAllocation() = default;
    DeviceSourceOwnedAllocation(const DeviceSourceOwnedAllocation&) = delete;
    DeviceSourceOwnedAllocation& operator=(const DeviceSourceOwnedAllocation&) = delete;
    ~DeviceSourceOwnedAllocation() {
        if (wrapped != nullptr) gpu_device_allocation_detach(wrapped);
        gpu_device_allocation_release(&allocation);
    }
    // 0 on success, else the Halide error code.
    int wrap(halide_buffer_t* buffer) {
        const int rc = gpu_device_allocation_wrap(buffer, allocation);
        if (rc == 0) wrapped = buffer;
        return rc;
    }
};

// Not movable: the region bindings hold the address of the buffers. Each
// buffer is declared before its binding, so the bindings detach first.
struct DeviceSourceUpload {
    Halide::Runtime::Buffer<const void> host_view;
    std::optional<RawDeviceArenaRegionBinding> host_view_binding;
    std::optional<DeviceSourceOwnedAllocation> host_view_owned;  // owning mode
    Halide::Runtime::Buffer<const void> device_copy;
    std::optional<RawDeviceArenaRegionBinding> device_copy_binding;
    std::optional<DeviceSourceOwnedAllocation> device_copy_owned;  // owning mode
    // stage_widened() without an upload region: the widened copy Halide uploads.
    std::vector<uint16_t> widened;
    RawPersistentDeviceArena* arena = nullptr;
    size_t region_bytes = 0;
    double memcpy_ms = 0.0;
    // The first failure of staging (host cache flush after the staging memcpy;
    // owning mode: allocation or wrap); upload() reports it.
    int flush_rc = 0;

    DeviceSourceUpload() = default;
    explicit DeviceSourceUpload(DeviceSourceMemory memory_source) : memory(memory_source) {}
    DeviceSourceUpload(const DeviceSourceUpload&) = delete;
    DeviceSourceUpload& operator=(const DeviceSourceUpload&) = delete;

    // `data` holds `height` rows of `row_stride_bytes`; `shape` describes it as
    // the kernel reads it (elements of `type`); `pixel_bytes` is the byte
    // extent that shape covers (the last row may be shorter than the stride
    // and is never read past). Owning mode ignores `lane_arena`.
    void stage(RawPersistentDeviceArena* lane_arena, const void* data, size_t row_stride_bytes,
               uint32_t height, int dimensions, const halide_dimension_t* shape,
               size_t pixel_bytes, halide_type_t type = halide_type_of<uint16_t>()) {
        void* const region_host = acquire_region(lane_arena, row_stride_bytes * height);
        if (region_host == nullptr && owns_memory()) return;  // flush_rc names the failure
        const void* view_host = data;
        if (region_host != nullptr) {
            const auto memcpy_t0 = std::chrono::steady_clock::now();
            std::memcpy(region_host, data, pixel_bytes);
            finish_staging_copy(memcpy_t0, pixel_bytes);
            view_host = region_host;
        }
        bind_view(view_host, region_host != nullptr, dimensions, shape, type);
    }

    // `data` holds `height` rows of `row_elements` bytes, `src_row_stride_bytes`
    // apart; the kernels read dense uint16 rows of `row_elements` described by
    // `shape`.
    void stage_widened(RawPersistentDeviceArena* lane_arena, const uint8_t* data,
                       size_t src_row_stride_bytes, size_t row_elements, uint32_t height,
                       int dimensions, const halide_dimension_t* shape) {
        const size_t widened_bytes = row_elements * sizeof(uint16_t) * height;
        void* const region_host = acquire_region(lane_arena, widened_bytes);
        if (region_host == nullptr && owns_memory()) return;  // flush_rc names the failure
        uint16_t* view_host = static_cast<uint16_t*>(region_host);
        if (view_host == nullptr) {
            widened.resize(row_elements * height);
            view_host = widened.data();
        }
        const auto memcpy_t0 = std::chrono::steady_clock::now();
        widen_bytes_to_uint16(data, src_row_stride_bytes, row_elements, height, view_host);
        if (region_host != nullptr) finish_staging_copy(memcpy_t0, widened_bytes);
        bind_view(view_host, region_host != nullptr, dimensions, shape,
                  halide_type_of<uint16_t>());
    }

    // 0 on success, else the Halide error code.
    int upload() {
        if (flush_rc != 0) return flush_rc;
        if (!host_view_binding && !owns_memory()) {
            host_view.set_host_dirty();
            const int rc = host_view.copy_to_device(dng_halide_gpu_device_interface());
            if (rc == 0) {
                gpu_transfer_note(GpuTransferKind::kHostToDevice, host_view.size_in_bytes());
            }
            return rc;
        }
        // The upload region's host and device sides are the same bytes.
        host_view.set_host_dirty(false);
        host_view.set_device_dirty(false);
        if (gpu_capability_record().unified_memory) return 0;
        device_copy = Halide::Runtime::Buffer<const void>(
            host_view.type(), static_cast<const void*>(nullptr), host_view.dimensions(),
            host_view.raw_buffer()->dim);
        if (owns_memory()) {
            device_copy_owned.emplace();
            if (!gpu_device_allocation_create(region_bytes, false,
                                              &device_copy_owned->allocation)) {
                device_copy_owned.reset();
                return halide_error_code_device_malloc_failed;
            }
            const int rc = device_copy_owned->wrap(device_copy.raw_buffer());
            if (rc != 0) return rc;
        } else {
            device_copy_binding.emplace(arena, device_copy.raw_buffer(),
                                        RawDeviceArenaRegion::kUploadDeviceRegion, region_bytes);
            if (!*device_copy_binding) {
                // The discrete device reads the host-visible region directly.
                device_copy_binding.reset();
                return 0;
            }
        }
        return raw_device_arena_copy(host_view.raw_buffer(), device_copy.raw_buffer());
    }

    // The buffer the kernels read, of the staged element type.
    Halide::Runtime::Buffer<const void>& kernel_buffer() {
        return device_copy_binding || device_copy_owned ? device_copy : host_view;
    }
    // kernel_buffer() of a uint16 upload (stage() with the default type, or
    // stage_widened()).
    Halide::Runtime::Buffer<const uint16_t>& kernel_source() {
        return kernel_buffer().as<const uint16_t>();
    }

 private:
    DeviceSourceMemory memory = DeviceSourceMemory::kLaneRegion;

    bool owns_memory() const { return memory == DeviceSourceMemory::kOwned; }

    // The lane's upload region of `bytes` (nullptr: no arena or no region);
    // owning mode: a new owned host-visible allocation (nullptr and flush_rc
    // set when the device refuses it).
    void* acquire_region(RawPersistentDeviceArena* lane_arena, size_t bytes) {
        region_bytes = bytes;
        if (owns_memory()) {
            host_view_owned.emplace();
            if (!gpu_device_allocation_create(bytes, true, &host_view_owned->allocation)) {
                host_view_owned.reset();
                flush_rc = halide_error_code_device_malloc_failed;
                return nullptr;
            }
            return host_view_owned->allocation.host;
        }
        arena = lane_arena;
        return arena == nullptr ? nullptr
                                : arena->ensure_region_host_pointer(
                                      RawDeviceArenaRegion::kSourceMosaicRegion, region_bytes);
    }

    // Accounting and cache flush after the staging copy into the region.
    void finish_staging_copy(std::chrono::steady_clock::time_point copy_t0, size_t bytes) {
        memcpy_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - copy_t0)
                        .count();
        gpu_transfer_note(GpuTransferKind::kCpuCopy, bytes);
        flush_rc = owns_memory()
                       ? gpu_device_allocation_flush_host_writes(host_view_owned->allocation, bytes)
                       : arena->flush_region_host_writes(RawDeviceArenaRegion::kSourceMosaicRegion,
                                                         bytes);
    }

    void bind_view(const void* view_host, bool in_region, int dimensions,
                   const halide_dimension_t* shape, halide_type_t type) {
        if (owns_memory()) {
            // No host pointer: the kernels read the owned allocation's device side.
            host_view = Halide::Runtime::Buffer<const void>(
                type, static_cast<const void*>(nullptr), dimensions, shape);
            const int rc = host_view_owned->wrap(host_view.raw_buffer());
            if (flush_rc == 0) flush_rc = rc;
            return;
        }
        host_view = Halide::Runtime::Buffer<const void>(type, view_host, dimensions, shape);
        if (in_region) {
            host_view_binding.emplace(arena, host_view.raw_buffer(),
                                      RawDeviceArenaRegion::kSourceMosaicRegion, region_bytes);
            if (!*host_view_binding) host_view_binding.reset();
        }
    }
};

}  // namespace ceyx

#endif  // CEYX_DEVICE_SOURCE_UPLOAD_H
