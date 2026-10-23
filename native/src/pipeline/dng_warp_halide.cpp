#include "dng_warp_halide.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "HalideBuffer.h"
#include "dng_demosaic_bilinear.h"
#include "dng_demosaic_warp.h"
#include "device_source_upload.h"
#include "dng_halide_device.h"
#include "gpu_transfer_counters.h"
#include "raw_persistent_device_arena.h"
#include "rectilinear_warp.h"

#include <dng_host.h>
#include <dng_lens_correction.h>
#include <dng_negative.h>
#include <dng_pixel_buffer.h>
#include <dng_rect.h>
#include <dng_utils.h>

namespace {

using Halide::Runtime::Buffer;

// CFA phase normalization: red_x / red_y are the column / row parity of the
// red CFA site (see dng_mosaic_halide.h). Anything outside {0,1} is a caller
// bug; clamp to the RGGB default rather than feeding the kernel garbage.
inline int normalizeCfaPhase(int v) {
    return (v == 1) ? 1 : 0;
}

struct WarpRuntimeParams {
    double center_x = 0.0;
    double center_y = 0.0;
    double norm_radius = 1.0;
    double inv_norm_radius = 1.0;
    double pixel_scale_v = 1.0;
    double pixel_scale_v_inv = 1.0;
};

struct TileClippingGrid {
    int tile_width = 1;
    int tile_height = 1;
    int tiles_x = 1;
    int tiles_y = 1;
    std::vector<int32_t> bounds;  // [kind(4), tile_x, tile_y]

    int32_t get(int kind, int tx, int ty) const {
        const size_t idx = static_cast<size_t>(kind) +
                           4u * (static_cast<size_t>(tx) + static_cast<size_t>(tiles_x) * ty);
        return bounds[idx];
    }
};

WarpRuntimeParams buildRuntimeParams(int width, int height, const WarpRectilinearParams& params) {
    WarpRuntimeParams runtime;

    const dng_rect bounds(0, 0, height, width);
    runtime.center_x = Lerp_real64(static_cast<double>(bounds.l),
                                   static_cast<double>(bounds.r),
                                   params.center_h64);
    runtime.center_y = Lerp_real64(static_cast<double>(bounds.t),
                                   static_cast<double>(bounds.b),
                                   params.center_v64);

    runtime.pixel_scale_v = 1.0 / params.pixel_aspect_ratio64;
    runtime.pixel_scale_v_inv = params.pixel_aspect_ratio64;

    dng_rect square_bounds(bounds);
    square_bounds.b = square_bounds.t +
                      Round_int32(runtime.pixel_scale_v * static_cast<double>(square_bounds.H()));

    const dng_point_real64 square_center(
        Lerp_real64(static_cast<double>(square_bounds.t),
                    static_cast<double>(square_bounds.b),
                    params.center_v64),
        Lerp_real64(static_cast<double>(square_bounds.l),
                    static_cast<double>(square_bounds.r),
                    params.center_h64));

    runtime.norm_radius = MaxDistancePointToRect(square_center, square_bounds);
    runtime.inv_norm_radius = 1.0 / runtime.norm_radius;
    return runtime;
}

int computeSdkTileExtent(int extent) {
    if (extent <= 0) {
        return 1;
    }
    constexpr int kMaxTileExtent = 256;
    const int count = (extent + kMaxTileExtent - 1) / kMaxTileExtent;
    return std::max(1, (extent + count - 1) / count);
}

inline int warpPlaneIndex(int channel, const WarpRectilinearParams& params) {
    if (params.planes == 0 || params.planes == 1) {
        return 0;
    }
    if (channel >= 0 && channel < static_cast<int>(params.planes)) {
        return channel;
    }
    return 0;
}

void getSrcPixelPosition(double dst_x,
                         double dst_y,
                         int plane,
                         const WarpRuntimeParams& runtime,
                         const WarpRectilinearParams& params,
                         double& src_x,
                         double& src_y) {
    const double* rad = params.rad_params64[plane];
    const double* tan = params.tan_params64[plane];
    const double diff_x = dst_x - runtime.center_x;
    const double diff_y = dst_y - runtime.center_y;
    const double diff_norm_x = diff_x * runtime.inv_norm_radius;
    const double diff_norm_y = diff_y * runtime.inv_norm_radius;
    const double diff_scaled_x = diff_norm_x;
    const double diff_scaled_y = diff_norm_y * runtime.pixel_scale_v;
    const double rr = std::min(diff_scaled_x * diff_scaled_x + diff_scaled_y * diff_scaled_y, 1.0);

    const double ratio = rad[0] + rr * (rad[1] + rr * (rad[2] + rr * rad[3]));

    const double tan_v = tan[0] * (rr + 2.0 * diff_scaled_y * diff_scaled_y) +
                         2.0 * tan[1] * diff_scaled_x * diff_scaled_y;
    const double tan_h = tan[1] * (rr + 2.0 * diff_scaled_x * diff_scaled_x) +
                         2.0 * tan[0] * diff_scaled_x * diff_scaled_y;

    if (params.is_tan_nop_all) {
        src_x = runtime.center_x + (dst_x - runtime.center_x) * ratio;
        src_y = runtime.center_y + (dst_y - runtime.center_y) * ratio;
        return;
    }

    if (params.is_rad_nop_all) {
        src_x = dst_x + runtime.norm_radius * tan_h;
        src_y = dst_y + runtime.norm_radius * tan_v * runtime.pixel_scale_v_inv;
        return;
    }

    src_x = runtime.center_x + runtime.norm_radius * (diff_norm_x * ratio + tan_h);
    src_y = runtime.center_y +
            runtime.norm_radius * (diff_norm_y * ratio + tan_v * runtime.pixel_scale_v_inv);
}

TileClippingGrid buildTileClippingGrid(int width,
                                       int height,
                                       int dst_planes,
                                       const WarpRuntimeParams& runtime,
                                       const WarpRectilinearParams& params) {
    TileClippingGrid grid;
    grid.tile_width = computeSdkTileExtent(width);
    grid.tile_height = computeSdkTileExtent(height);
    grid.tiles_x = std::max(1, (width + grid.tile_width - 1) / grid.tile_width);
    grid.tiles_y = std::max(1, (height + grid.tile_height - 1) / grid.tile_height);
    grid.bounds.assign(static_cast<size_t>(4 * grid.tiles_x * grid.tiles_y), 0);

    constexpr int kKernelRadius = 2;
    constexpr int kBicubicWidth = 4;

    for (int ty = 0; ty < grid.tiles_y; ++ty) {
        const int t = ty * grid.tile_height;
        const int b = std::min(height, t + grid.tile_height);
        for (int tx = 0; tx < grid.tiles_x; ++tx) {
            const int l = tx * grid.tile_width;
            const int r = std::min(width, l + grid.tile_width);

            int32_t xMin = std::numeric_limits<int32_t>::max();
            int32_t xMax = std::numeric_limits<int32_t>::min();
            int32_t yMin = std::numeric_limits<int32_t>::max();
            int32_t yMax = std::numeric_limits<int32_t>::min();

            for (int plane = 0; plane < dst_planes; ++plane) {
                const int p = warpPlaneIndex(plane, params);

                for (int c = l; c < r; ++c) {
                    double sx = 0.0;
                    double sy = 0.0;
                    getSrcPixelPosition(static_cast<double>(c), static_cast<double>(t), p, runtime, params, sx, sy);
                    yMin = std::min(yMin, static_cast<int32_t>(std::floor(sy)));

                    getSrcPixelPosition(static_cast<double>(c),
                                        static_cast<double>(b - 1),
                                        p,
                                        runtime,
                                        params,
                                        sx,
                                        sy);
                    yMax = std::max(yMax, static_cast<int32_t>(std::ceil(sy)));
                }

                for (int rr = t; rr < b; ++rr) {
                    double sx = 0.0;
                    double sy = 0.0;
                    getSrcPixelPosition(static_cast<double>(l), static_cast<double>(rr), p, runtime, params, sx, sy);
                    xMin = std::min(xMin, static_cast<int32_t>(std::floor(sx)));

                    getSrcPixelPosition(static_cast<double>(r - 1),
                                        static_cast<double>(rr),
                                        p,
                                        runtime,
                                        params,
                                        sx,
                                        sy);
                    xMax = std::max(xMax, static_cast<int32_t>(std::ceil(sx)));
                }
            }

            const int32_t hMin = xMin - kKernelRadius;
            const int32_t vMin = yMin - kKernelRadius;
            const int32_t hMax = xMax + kKernelRadius - kBicubicWidth;
            const int32_t vMax = yMax + kKernelRadius - kBicubicWidth;

            const size_t base = 4u * (static_cast<size_t>(tx) + static_cast<size_t>(grid.tiles_x) * ty);
            grid.bounds[base + 0] = hMin;
            grid.bounds[base + 1] = hMax;
            grid.bounds[base + 2] = vMin;
            grid.bounds[base + 3] = vMax;
        }
    }

    return grid;
}

bool imageToInterleaved(dng_image* image,
                        std::vector<uint16_t>& data,
                        uint32_t& width,
                        uint32_t& height,
                        uint32_t& planes) {
    if (!image || image->PixelType() != ttShort) {
        return false;
    }
    width = image->Width();
    height = image->Height();
    planes = image->Planes();
    data.resize(static_cast<size_t>(width) * height * planes);

    dng_pixel_buffer buffer;
    buffer.fArea = image->Bounds();
    buffer.fPlane = 0;
    buffer.fPlanes = planes;
    buffer.fPixelType = ttShort;
    buffer.fPixelSize = sizeof(uint16_t);
    buffer.fData = data.data();
    buffer.fRowStep = static_cast<int32>(width * planes);
    buffer.fColStep = static_cast<int32>(planes);
    buffer.fPlaneStep = 1;
    image->Get(buffer);
    return true;
}

bool writeInterleavedToImage(dng_image* image,
                             const std::vector<uint16_t>& data,
                             uint32_t width,
                             uint32_t height,
                             uint32_t planes) {
    if (!image || image->Width() != width || image->Height() != height || image->Planes() != planes) {
        return false;
    }

    dng_pixel_buffer buffer;
    buffer.fArea = image->Bounds();
    buffer.fPlane = 0;
    buffer.fPlanes = planes;
    buffer.fPixelType = ttShort;
    buffer.fPixelSize = sizeof(uint16_t);
    buffer.fData = const_cast<uint16_t*>(data.data());
    buffer.fRowStep = static_cast<int32>(width * planes);
    buffer.fColStep = static_cast<int32>(planes);
    buffer.fPlaneStep = 1;
    image->Put(buffer);
    return true;
}

// The radial / tangential coefficients as the 2-D (coefficient, plane) buffers
// both warp kernels declare.
struct WarpCoefficientBuffers {
    std::vector<float> rad_storage;
    std::vector<float> tan_storage;
    Buffer<float> rad_buf;
    Buffer<float> tan_buf;

    explicit WarpCoefficientBuffers(const WarpRectilinearParams& params) {
        const int plane_count = static_cast<int>(std::max<uint32_t>(1, params.planes));
        rad_storage.assign(static_cast<size_t>(4 * plane_count), 0.0f);
        tan_storage.assign(static_cast<size_t>(2 * plane_count), 0.0f);
        for (int plane = 0; plane < plane_count; ++plane) {
            for (int i = 0; i < 4; ++i) {
                rad_storage[static_cast<size_t>(plane * 4 + i)] = params.rad_params[plane][i];
            }
            for (int i = 0; i < 2; ++i) {
                tan_storage[static_cast<size_t>(plane * 2 + i)] = params.tan_params[plane][i];
            }
        }
        rad_buf = Buffer<float>(rad_storage.data(), 4, plane_count);
        tan_buf = Buffer<float>(tan_storage.data(), 2, plane_count);
        rad_buf.set_host_dirty();
        tan_buf.set_host_dirty();
    }
    WarpCoefficientBuffers(const WarpCoefficientBuffers&) = delete;
    WarpCoefficientBuffers& operator=(const WarpCoefficientBuffers&) = delete;
};

bool runWarpHalideAot(const uint16_t* src_interleaved_rgb,
                      int width,
                      int height,
                      int planes,
                      const WarpRectilinearParams& params,
                      uint16_t* dst_interleaved_rgb) {
    if (!src_interleaved_rgb || !dst_interleaved_rgb || width <= 0 || height <= 0 || planes <= 0) {
        return false;
    }

    const WarpRuntimeParams runtime = buildRuntimeParams(width, height, params);
    const TileClippingGrid tile_grid = buildTileClippingGrid(width, height, planes, runtime, params);

    Buffer<uint16_t> src_buf =
        Buffer<uint16_t>::make_interleaved(const_cast<uint16_t*>(src_interleaved_rgb), width, height, planes);
    Buffer<uint16_t> dst_buf =
        Buffer<uint16_t>::make_interleaved(dst_interleaved_rgb, width, height, planes);
    WarpCoefficientBuffers coefficients(params);
    Buffer<int32_t> tile_bounds_buf(const_cast<int32_t*>(tile_grid.bounds.data()),
                                    4,
                                    tile_grid.tiles_x,
                                    tile_grid.tiles_y);

    src_buf.set_host_dirty();
    ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kHostToDevice, src_buf.size_in_bytes());
    tile_bounds_buf.set_host_dirty();
    dst_buf.set_host_dirty(false);

    const int result = rectilinear_warp(src_buf.raw_buffer(),
                                        coefficients.rad_buf.raw_buffer(),
                                        coefficients.tan_buf.raw_buffer(),
                                        tile_bounds_buf.raw_buffer(),
                                        static_cast<int32_t>(params.planes),
                                        static_cast<float>(runtime.center_x),
                                        static_cast<float>(runtime.center_y),
                                        static_cast<float>(runtime.norm_radius),
                                        static_cast<float>(runtime.inv_norm_radius),
                                        static_cast<float>(runtime.pixel_scale_v),
                                        static_cast<float>(runtime.pixel_scale_v_inv),
                                        params.is_rad_nop_all ? 1 : 0,
                                        params.is_tan_nop_all ? 1 : 0,
                                        static_cast<int32_t>(tile_grid.tile_width),
                                        static_cast<int32_t>(tile_grid.tile_height),
                                        dst_buf.raw_buffer());
    if (result != 0) {
        return false;
    }
    if (dst_buf.copy_to_host() != 0) return false;
    ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kDeviceToHost, dst_buf.size_in_bytes());
    return true;
}

}  // namespace

// The Stage3 output lives only on the device: host == nullptr, bound to the
// lane arena region or allocated here, detached or freed when the handle is
// released (or earlier by the Stage4 runner,
// which frees a consumed source; the Buffer then sees device == 0).
struct DngStage3DeviceHandle {
    WarpRectilinearParams warp_params;
    std::unique_ptr<TileClippingGrid> tile_grid;
    std::unique_ptr<WarpCoefficientBuffers> coefficients;
    ceyx::DeviceSourceUpload source;
    Buffer<int32_t> tile_bounds_buf;
    // Declared before its binding, so the binding detaches first.
    Buffer<uint16_t> dst_buf;
    std::optional<ceyx::RawDeviceArenaRegionBinding> dst_binding;
};

bool extractWarpRectilinearParams(const dng_opcode_WarpRectilinear& opcode,
                                  double pixelAspectRatio,
                                  WarpRectilinearParams& params) {
    const dng_warp_params_rectilinear& warp = opcode.WarpParams();
    if (warp.fPlanes == 0 || warp.fPlanes > 4) {
        return false;
    }

    params = WarpRectilinearParams{};
    params.planes = warp.fPlanes;
    params.center_h = static_cast<float>(warp.fCenter.h);
    params.center_v = static_cast<float>(warp.fCenter.v);
    params.pixel_aspect_ratio = static_cast<float>(pixelAspectRatio);
    params.center_h64 = warp.fCenter.h;
    params.center_v64 = warp.fCenter.v;
    params.pixel_aspect_ratio64 = pixelAspectRatio;
    params.is_rad_nop_all = true;
    params.is_tan_nop_all = true;

    for (uint32_t plane = 0; plane < warp.fPlanes; ++plane) {
        for (int i = 0; i < 4; ++i) {
            params.rad_params[plane][i] = static_cast<float>(warp.fRadParams[plane][i]);
            params.rad_params64[plane][i] = warp.fRadParams[plane][i];
        }
        for (int i = 0; i < 2; ++i) {
            params.tan_params[plane][i] = static_cast<float>(warp.fTanParams[plane][i]);
            params.tan_params64[plane][i] = warp.fTanParams[plane][i];
        }

        const bool is_rad_nop =
            (warp.fRadParams[plane][0] == 1.0 &&
             warp.fRadParams[plane][1] == 0.0 &&
             warp.fRadParams[plane][2] == 0.0 &&
             warp.fRadParams[plane][3] == 0.0);
        const bool is_tan_nop =
            (warp.fTanParams[plane][0] == 0.0 &&
             warp.fTanParams[plane][1] == 0.0);
        params.is_rad_nop_all = params.is_rad_nop_all && is_rad_nop;
        params.is_tan_nop_all = params.is_tan_nop_all && is_tan_nop;
    }
    return true;
}

WarpRectilinearParams identityWarpRectilinearParams() {
    WarpRectilinearParams params{};
    params.planes = 3;
    params.is_rad_nop_all = true;
    params.is_tan_nop_all = true;
    for (int plane = 0; plane < 3; ++plane) {
        params.rad_params[plane][0] = 1.0f;
        params.rad_params64[plane][0] = 1.0;
    }
    return params;
}

bool apply_warp_rectilinear_to_image(dng_negative& negative,
                                     const dng_opcode_WarpRectilinear& opcode,
                                     AutoPtr<dng_image>& image) {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t planes = 0;
    std::vector<uint16_t> src_data;
    if (!imageToInterleaved(image.Get(), src_data, width, height, planes)) {
        return false;
    }

    WarpRectilinearParams params;
    if (!extractWarpRectilinearParams(opcode,
                                      negative.PixelAspectRatio(),
                                      params)) {
        return false;
    }

    std::vector<uint16_t> dst_data(src_data.size());
    if (!runWarpHalideAot(src_data.data(),
                          static_cast<int>(width),
                          static_cast<int>(height),
                          static_cast<int>(planes),
                          params,
                          dst_data.data())) {
        return false;
    }

    return writeInterleavedToImage(image.Get(), dst_data, width, height, planes);
}

DngStage3DeviceHandle* dng_stage3_device_dispatch(const uint16_t* src_bayer,
                                                  int width,
                                                  int height,
                                                  const WarpRectilinearParams* warp,
                                                  int red_x,
                                                  int red_y,
                                                  ceyx::RawPersistentDeviceArena* arena,
                                                  bool stage3_stays_on_device) {
    const halide_device_interface_t* device_interface = dng_halide_gpu_device_interface();
    if (!src_bayer || width <= 0 || height <= 0 || device_interface == nullptr) {
        return nullptr;
    }

    auto handle = std::make_unique<DngStage3DeviceHandle>();
    // The dense mosaic, staged and uploaded the same way as the RAW route.
    const size_t row_bytes = static_cast<size_t>(width) * sizeof(uint16_t);
    const halide_dimension_t source_shape[2] = {{0, width, 1, 0}, {0, height, width, 0}};
    handle->source.stage(arena, src_bayer, row_bytes, static_cast<uint32_t>(height), 2,
                         source_shape, row_bytes * static_cast<size_t>(height));
    if (handle->source.upload() != 0) {
        return nullptr;
    }
    // Interleaved RGB16 with no host allocation. A pipeline output with
    // host == nullptr AND device == 0 is a bounds query, so the device side is
    // bound (lane arena region) or allocated before the kernel runs. The arena
    // region is device-only on a discrete device, so it serves only a Stage3
    // that Stage4 reads on the device; the OpcodeList3 host step copies the
    // Halide allocation back instead.
    handle->dst_buf = Buffer<uint16_t>::make_interleaved(nullptr, width, height, 3);
    if (arena != nullptr && stage3_stays_on_device) {
        handle->dst_binding.emplace(arena, handle->dst_buf.raw_buffer(),
                                    ceyx::RawDeviceArenaRegion::kStageThreeInterleavedRgb16Region,
                                    handle->dst_buf.size_in_bytes());
        if (!*handle->dst_binding) handle->dst_binding.reset();
    }
    if (!handle->dst_binding && handle->dst_buf.device_malloc(device_interface) != 0) {
        return nullptr;
    }

    const halide_buffer_t* source = handle->source.kernel_source().raw_buffer();
    int result = 0;
    if (warp == nullptr) {
        result = dng_demosaic_bilinear(const_cast<halide_buffer_t*>(source),
                                       normalizeCfaPhase(red_x),
                                       normalizeCfaPhase(red_y),
                                       handle->dst_buf.raw_buffer());
    } else {
        handle->warp_params = *warp;
        const WarpRuntimeParams runtime = buildRuntimeParams(width, height, *warp);
        handle->tile_grid = std::make_unique<TileClippingGrid>(
            buildTileClippingGrid(width, height, 3, runtime, *warp));
        handle->coefficients = std::make_unique<WarpCoefficientBuffers>(handle->warp_params);
        handle->tile_bounds_buf = Buffer<int32_t>(handle->tile_grid->bounds.data(),
                                                  4,
                                                  handle->tile_grid->tiles_x,
                                                  handle->tile_grid->tiles_y);
        handle->tile_bounds_buf.set_host_dirty();
        result = dng_demosaic_warp(const_cast<halide_buffer_t*>(source),
                                   handle->coefficients->rad_buf.raw_buffer(),
                                   handle->coefficients->tan_buf.raw_buffer(),
                                   handle->tile_bounds_buf.raw_buffer(),
                                   static_cast<int32_t>(warp->planes),
                                   static_cast<float>(runtime.center_x),
                                   static_cast<float>(runtime.center_y),
                                   static_cast<float>(runtime.norm_radius),
                                   static_cast<float>(runtime.inv_norm_radius),
                                   static_cast<float>(runtime.pixel_scale_v),
                                   static_cast<float>(runtime.pixel_scale_v_inv),
                                   warp->is_rad_nop_all ? 1 : 0,
                                   warp->is_tan_nop_all ? 1 : 0,
                                   static_cast<int32_t>(handle->tile_grid->tile_width),
                                   static_cast<int32_t>(handle->tile_grid->tile_height),
                                   normalizeCfaPhase(red_x),
                                   normalizeCfaPhase(red_y),
                                   handle->dst_buf.raw_buffer());
    }
    if (result != 0) {
        return nullptr;
    }
    return handle.release();
}

halide_buffer_t* dng_stage3_device_buffer(DngStage3DeviceHandle* handle) {
    return handle ? handle->dst_buf.raw_buffer() : nullptr;
}

bool dng_stage3_device_copy_to_host(DngStage3DeviceHandle* handle,
                                    uint16_t* dst_interleaved_rgb,
                                    int32_t row_step_elements) {
    if (!handle || !dst_interleaved_rgb) {
        return false;
    }
    const int width = handle->dst_buf.width();
    const int height = handle->dst_buf.height();
    if (row_step_elements < width * 3) {
        return false;
    }
    halide_dimension_t shape[3] = {
        {0, width, 3, 0},
        {0, height, row_step_elements, 0},
        {0, 3, 1, 0},
    };
    Buffer<uint16_t> host_view(dst_interleaved_rgb, 3, shape);
    if (halide_buffer_copy(nullptr, handle->dst_buf.raw_buffer(), nullptr,
                           host_view.raw_buffer()) != 0) {
        return false;
    }
    ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kDeviceToHost,
                            handle->dst_buf.size_in_bytes());
    return true;
}

void dng_stage3_device_release(DngStage3DeviceHandle* handle) {
    delete handle;
}
