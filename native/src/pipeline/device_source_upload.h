// device_source_upload.h — a decoder frame onto the GPU, the same way on every
// backend and for every route (DNG mosaic, RAW planes).
//
// stage() copies the frame once into the lane's upload region (host-visible on
// both arms; that memcpy is the route's one CPU copy). upload() then makes it
// readable by the kernels: a unified device reads the upload region in place;
// a discrete device reads a device-only copy (kUploadDeviceRegion) made with
// one device copy. With no lane arena, or a region the arena cannot supply,
// Halide uploads the view itself ("an arena failure is never a decode
// failure", raw_persistent_device_arena.h).
#ifndef CEYX_DEVICE_SOURCE_UPLOAD_H
#define CEYX_DEVICE_SOURCE_UPLOAD_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#include "HalideBuffer.h"
#include "dng_halide_device.h"
#include "gpu_capability.h"
#include "gpu_transfer_counters.h"
#include "raw_persistent_device_arena.h"

namespace ceyx {

// Not movable: the region bindings hold the address of the buffers. Each
// buffer is declared before its binding, so the bindings detach first.
struct DeviceSourceUpload {
    Halide::Runtime::Buffer<const uint16_t> host_view;
    std::optional<RawDeviceArenaRegionBinding> host_view_binding;
    Halide::Runtime::Buffer<const uint16_t> device_copy;
    std::optional<RawDeviceArenaRegionBinding> device_copy_binding;
    RawPersistentDeviceArena* arena = nullptr;
    size_t region_bytes = 0;
    double memcpy_ms = 0.0;
    // The host cache flush after the staging memcpy; upload() reports it.
    int flush_rc = 0;

    DeviceSourceUpload() = default;
    DeviceSourceUpload(const DeviceSourceUpload&) = delete;
    DeviceSourceUpload& operator=(const DeviceSourceUpload&) = delete;

    // `data` holds `height` rows of `row_stride_bytes`; `shape` describes it as
    // the kernel reads it; `pixel_bytes` is the byte extent that shape covers
    // (the last row may be shorter than the stride and is never read past).
    void stage(RawPersistentDeviceArena* lane_arena, const void* data, size_t row_stride_bytes,
               uint32_t height, int dimensions, const halide_dimension_t* shape,
               size_t pixel_bytes) {
        arena = lane_arena;
        region_bytes = row_stride_bytes * height;
        void* const region_host =
            arena == nullptr ? nullptr
                             : arena->ensure_region_host_pointer(
                                   RawDeviceArenaRegion::kSourceMosaicRegion, region_bytes);
        const void* view_host = data;
        if (region_host != nullptr) {
            const auto memcpy_t0 = std::chrono::steady_clock::now();
            std::memcpy(region_host, data, pixel_bytes);
            memcpy_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - memcpy_t0)
                            .count();
            gpu_transfer_note(GpuTransferKind::kCpuCopy, pixel_bytes);
            flush_rc = arena->flush_region_host_writes(RawDeviceArenaRegion::kSourceMosaicRegion,
                                                       pixel_bytes);
            view_host = region_host;
        }
        host_view = Halide::Runtime::Buffer<const uint16_t>(
            static_cast<const uint16_t*>(view_host), dimensions, shape);
        if (region_host != nullptr) {
            host_view_binding.emplace(arena, host_view.raw_buffer(),
                                      RawDeviceArenaRegion::kSourceMosaicRegion, region_bytes);
            if (!*host_view_binding) host_view_binding.reset();
        }
    }

    // 0 on success, else the Halide error code.
    int upload() {
        if (flush_rc != 0) return flush_rc;
        if (!host_view_binding) {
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
        device_copy = Halide::Runtime::Buffer<const uint16_t>(
            static_cast<const uint16_t*>(nullptr), host_view.dimensions(),
            host_view.raw_buffer()->dim);
        device_copy_binding.emplace(arena, device_copy.raw_buffer(),
                                    RawDeviceArenaRegion::kUploadDeviceRegion, region_bytes);
        if (!*device_copy_binding) {
            // The discrete device reads the host-visible region directly.
            device_copy_binding.reset();
            return 0;
        }
        return raw_device_arena_copy(host_view.raw_buffer(), device_copy.raw_buffer());
    }

    // The buffer the kernels read.
    Halide::Runtime::Buffer<const uint16_t>& kernel_source() {
        return device_copy_binding ? device_copy : host_view;
    }
};

}  // namespace ceyx

#endif  // CEYX_DEVICE_SOURCE_UPLOAD_H
