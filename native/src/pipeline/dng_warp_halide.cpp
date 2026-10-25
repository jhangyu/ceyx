#include "dng_warp_halide.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <future>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "HalideBuffer.h"
#include "dng_demosaic_bilinear.h"
#include "dng_demosaic_warp.h"
#include "device_source_upload.h"
#include "dng_halide_device.h"
#include "../../generators/warp_fixed_point.h"
#include "gpu_transfer_counters.h"
#include "raw_persistent_device_arena.h"
#include "rectilinear_warp.h"
#include "stage3_segment_request.h"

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

    // Each row of tiles writes only its own bounds entries, so the rows run on
    // separate threads (a 60 MP frame evaluates millions of edge positions).
    const auto build_tile_row = [&](int ty) {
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
    };

    const int bands = std::max(1, std::min(static_cast<int>(std::thread::hardware_concurrency()), grid.tiles_y));
    std::vector<std::future<void>> band_results;
    band_results.reserve(static_cast<size_t>(bands));
    for (int band = 0; band < bands; ++band) {
        band_results.push_back(std::async(std::launch::async, [&, band] {
            for (int ty = band; ty < grid.tiles_y; ty += bands) {
                build_tile_row(ty);
            }
        }));
    }
    for (std::future<void>& band_result : band_results) {
        band_result.get();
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

// `value` as an int32 with `fraction_bits` fraction bits. Fails loudly when
// |value| is not below `limit`, the range the kernel's format allows
// (generators/warp_fixed_point.h).
bool toFixedPoint(double value, int fraction_bits, double limit, const char* name, int32_t& out) {
    if (!std::isfinite(value) || !(std::fabs(value) < limit)) {
        std::fprintf(stderr,
                     "[Warp] %s = %.17g is outside the kernel's fixed-point range "
                     "(|value| < %.17g expected)\n",
                     name, value, limit);
        return false;
    }
    out = static_cast<int32_t>(std::llround(std::ldexp(value, fraction_bits)));
    return true;
}

// 1 / radius (or pixel_scale_v / radius) as a mantissa in [2^28, 2^29) and the
// shift that turns a Q15 offset into a Q29 normalized offset:
// u = offset * mantissa >> shift.
bool toInverseRadius(double inverse, const char* name, int32_t& mantissa, int32_t& shift) {
    using namespace ceyx_warp;
    int exponent = 0;
    std::frexp(inverse, &exponent);  // inverse = f * 2^exponent, f in [0.5, 1)
    int scale = kInverseMantissaBits + 1 - exponent;
    double scaled = std::round(std::ldexp(inverse, scale));
    if (scaled >= std::ldexp(1.0, kInverseMantissaBits + 1)) {
        scale -= 1;
        scaled = std::round(std::ldexp(inverse, scale));
    }
    shift = kOffsetBits + scale - kNormalizedBits;
    if (!std::isfinite(inverse) || inverse <= 0.0 || shift < 15 || shift > 30) {
        std::fprintf(stderr,
                     "[Warp] %s = %.17g gives inverse shift %d (15..30 expected)\n",
                     name, inverse, shift);
        return false;
    }
    mantissa = static_cast<int32_t>(scaled);
    return true;
}

// The scalar arguments of both warp kernels in the integer formats of
// generators/warp_fixed_point.h. Coefficients are channel-major
// (warp_channel_coefficient in generators/dng_halide_utils.h); channel c uses
// opcode plane warpPlaneIndex(c); radial term 0 is stored as k0 - 1.
struct WarpKernelArguments {
    static constexpr int kChannels = 3;
    static constexpr int kRadialTerms = 4;
    static constexpr int kTangentialTerms = 2;
    int32_t radial[kChannels * kRadialTerms] = {};
    int32_t tangential[kChannels * kTangentialTerms] = {};
    int32_t center_x = 0;
    int32_t center_y = 0;
    int32_t inv_radius_x = 0;
    int32_t inv_shift_x = 0;
    int32_t inv_radius_y = 0;
    int32_t inv_shift_y = 0;
    int32_t radius_x = 0;
    int32_t radius_y = 0;
};

bool buildWarpKernelArguments(int width,
                              int height,
                              const WarpRuntimeParams& runtime,
                              const WarpRectilinearParams& params,
                              WarpKernelArguments& args) {
    using namespace ceyx_warp;
    if (width > kMaxExtent || height > kMaxExtent) {
        std::fprintf(stderr, "[Warp] image %dx%d exceeds the warp kernel's %dx%d limit\n",
                     width, height, kMaxExtent, kMaxExtent);
        return false;
    }
    for (int channel = 0; channel < WarpKernelArguments::kChannels; ++channel) {
        const int plane = warpPlaneIndex(channel, params);
        for (int term = 0; term < WarpKernelArguments::kRadialTerms; ++term) {
            const double value = params.rad_params64[plane][term] - (term == 0 ? 1.0 : 0.0);
            if (!toFixedPoint(value, kCoefficientBits, 1.0, "radial coefficient",
                              args.radial[channel * WarpKernelArguments::kRadialTerms + term])) {
                return false;
            }
        }
        for (int term = 0; term < WarpKernelArguments::kTangentialTerms; ++term) {
            if (!toFixedPoint(params.tan_params64[plane][term], kCoefficientBits, 1.0,
                              "tangential coefficient",
                              args.tangential[channel * WarpKernelArguments::kTangentialTerms + term])) {
                return false;
            }
        }
    }
    return toFixedPoint(runtime.center_x, kOffsetBits, kMaxExtent, "center_x", args.center_x) &&
           toFixedPoint(runtime.center_y, kOffsetBits, kMaxExtent, "center_y", args.center_y) &&
           toFixedPoint(runtime.norm_radius, kRadiusBits, kMaxRadius, "radius", args.radius_x) &&
           toFixedPoint(runtime.norm_radius * runtime.pixel_scale_v_inv, kRadiusBits, kMaxRadius,
                        "radius / pixel scale", args.radius_y) &&
           toInverseRadius(runtime.inv_norm_radius, "inverse radius", args.inv_radius_x,
                           args.inv_shift_x) &&
           toInverseRadius(runtime.inv_norm_radius * runtime.pixel_scale_v,
                           "inverse radius * pixel scale", args.inv_radius_y, args.inv_shift_y);
}

// One OpcodeList3 WarpRectilinear on the device: the kernel's inputs and its
// device-only interleaved RGB16 output. Everything the kernel reads lives here
// until the handle is released, because the GPU may still be running it.
// Held in a std::list so a step never moves (the Buffers point into it).
struct DeviceWarpStep {
    TileClippingGrid tile_grid;
    Buffer<int32_t> tile_bounds_buf;
    // A host-resident Stage3 source (after a host opcode): gathered here and
    // uploaded by the kernel call.
    std::vector<uint16_t> host_source_data;
    Buffer<uint16_t> host_source;
    Buffer<uint16_t> output;
};

// Inclusive source rect the bicubic taps of output tile `tile` read: the union,
// over the SDK clipping tiles the output tile meets, of
// [min_base, max_base + 3] per axis (taps base..base+3 of a base clamped to
// the tile's bounds, build_warp_bicubic_expr), clamped into the image. Clamping
// the ends (rather than intersecting) keeps the rect non-empty and makes the
// kernel's clamp to it equal its clamp to the whole image.
struct WarpTapRect {
    int64_t x_min, x_max, y_min, y_max;
};

constexpr int kBicubicLastTap = 3;

WarpTapRect warpTapRect(const TileClippingGrid& grid, const ceyx::GpuRect& tile,
                        int64_t width, int64_t height) {
    const int64_t tile_w = std::max(grid.tile_width, 1);
    const int64_t tile_h = std::max(grid.tile_height, 1);
    const auto tile_index = [](int64_t coord, int64_t extent, int count) {
        return static_cast<int>(std::clamp<int64_t>(coord / extent, 0, count - 1));
    };
    const int tx0 = tile_index(tile.x0, tile_w, grid.tiles_x);
    const int tx1 = tile_index(tile.x1 - 1, tile_w, grid.tiles_x);
    const int ty0 = tile_index(tile.y0, tile_h, grid.tiles_y);
    const int ty1 = tile_index(tile.y1 - 1, tile_h, grid.tiles_y);
    int64_t x_lo = std::numeric_limits<int64_t>::max(), x_hi = std::numeric_limits<int64_t>::min();
    int64_t y_lo = x_lo, y_hi = x_hi;
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            const int64_t h0 = grid.get(0, tx, ty), h1 = grid.get(1, tx, ty);
            const int64_t v0 = grid.get(2, tx, ty), v1 = grid.get(3, tx, ty);
            x_lo = std::min({x_lo, h0, h1});
            x_hi = std::max({x_hi, h0, h1});
            y_lo = std::min({y_lo, v0, v1});
            y_hi = std::max({y_hi, v0, v1});
        }
    }
    return {std::clamp<int64_t>(x_lo, 0, width - 1),
            std::clamp<int64_t>(x_hi + kBicubicLastTap, 0, width - 1),
            std::clamp<int64_t>(y_lo, 0, height - 1),
            std::clamp<int64_t>(y_hi + kBicubicLastTap, 0, height - 1)};
}

bool isWholeFrame(const ceyx::GpuRect& tile, int64_t width, int64_t height) {
    return tile.x0 == 0 && tile.y0 == 0 && tile.x1 == width && tile.y1 == height;
}

// The fused kernel materializes the demosaiced tap region with
// align_bounds(x/y, 8, 0) (DngDemosaicWarpGenerator.cpp schedule).
constexpr int64_t kDemosaicWarpFrameAlign = 8;
constexpr int64_t kStage3BytesPerPixel = 6;

int64_t roundUpToFrameAlign(int64_t n) {
    return (n + kDemosaicWarpFrameAlign - 1) / kDemosaicWarpFrameAlign * kDemosaicWarpFrameAlign;
}

}  // namespace

// The Stage3 output lives only on the device: host == nullptr, bound to the
// lane arena region or allocated here, detached or freed when the handle is
// released (or earlier by the Stage4 runner,
// which frees a consumed source; the Buffer then sees device == 0).
struct DngStage3DeviceHandle {
    std::unique_ptr<TileClippingGrid> tile_grid;
    ceyx::DeviceSourceUpload source;
    Buffer<int32_t> tile_bounds_buf;
    // Declared before its binding, so the binding detaches first.
    Buffer<uint16_t> dst_buf;
    std::optional<ceyx::RawDeviceArenaRegionBinding> dst_binding;
    // OpcodeList3 warps applied after the dispatch; the last one's output is
    // the current Stage3.
    std::list<DeviceWarpStep> warp_steps;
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
    params.center_h64 = warp.fCenter.h;
    params.center_v64 = warp.fCenter.v;
    params.pixel_aspect_ratio64 = pixelAspectRatio;
    params.is_rad_nop_all = true;
    params.is_tan_nop_all = true;

    for (uint32_t plane = 0; plane < warp.fPlanes; ++plane) {
        for (int i = 0; i < 4; ++i) {
            params.rad_params64[plane][i] = warp.fRadParams[plane][i];
        }
        for (int i = 0; i < 2; ++i) {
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
        params.rad_params64[plane][0] = 1.0;
    }
    return params;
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
        ceyx::GpuSegmentRequest request =
            ceyx::stage3_segment_request("dng_demosaic_bilinear", handle->dst_buf.raw_buffer());
        // 3x3 bilinear taps, CFA repeat 2.
        request.segmented.push_back(ceyx::stage3_cfa_input(source, 1, 2));
        result = ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect&,
                                                      halide_buffer_t* const* crops) {
            return dng_demosaic_bilinear(crops[1], normalizeCfaPhase(red_x),
                                         normalizeCfaPhase(red_y), width, height, crops[0]);
        });
    } else {
        const WarpRuntimeParams runtime = buildRuntimeParams(width, height, *warp);
        handle->tile_grid = std::make_unique<TileClippingGrid>(
            buildTileClippingGrid(width, height, 3, runtime, *warp));
        WarpKernelArguments args;
        if (!buildWarpKernelArguments(width, height, runtime, *warp, args)) {
            return nullptr;
        }
        handle->tile_bounds_buf = Buffer<int32_t>(handle->tile_grid->bounds.data(),
                                                  4,
                                                  handle->tile_grid->tiles_x,
                                                  handle->tile_grid->tiles_y);
        handle->tile_bounds_buf.set_host_dirty();
        const TileClippingGrid& grid = *handle->tile_grid;
        // The whole frame for an unsegmented dispatch, so it is today's kernel
        // call; a tile's own bicubic tap region otherwise.
        const auto taps = [&](const ceyx::GpuRect& tile) {
            return isWholeFrame(tile, width, height)
                       ? WarpTapRect{0, width - 1, 0, height - 1}
                       : warpTapRect(grid, tile, width, height);
        };
        // The demosaiced frame the kernel materializes for those taps.
        const auto frame = [&](const ceyx::GpuRect& tile) {
            const WarpTapRect t = taps(tile);
            return ceyx::GpuRect{t.x_min, t.y_min,
                                 t.x_min + roundUpToFrameAlign(t.x_max - t.x_min + 1),
                                 t.y_min + roundUpToFrameAlign(t.y_max - t.y_min + 1)};
        };
        ceyx::GpuSegmentRequest request =
            ceyx::stage3_segment_request("dng_demosaic_warp", handle->dst_buf.raw_buffer());
        request.segmented.push_back(
            {const_cast<halide_buffer_t*>(source), ceyx::GpuBindingRole::kInput,
             [&](const ceyx::GpuRect& tile) {
                 // 3x3 bilinear taps of the frame, CFA repeat 2.
                 return ceyx::gpu_region_expand_cfa(frame(tile), 1, 2, width, height);
             }});
        request.fixed.push_back(handle->tile_bounds_buf.raw_buffer());
        request.internal_bytes = [&](const ceyx::GpuRect& tile) {
            const ceyx::GpuRect f = frame(tile);
            return static_cast<uint64_t>((f.x1 - f.x0) * (f.y1 - f.y0) * kStage3BytesPerPixel);
        };
        result = ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect& tile,
                                                      halide_buffer_t* const* crops) {
            const WarpTapRect t = taps(tile);
            return dng_demosaic_warp(crops[1],
                                     args.radial[0], args.radial[1], args.radial[2], args.radial[3],
                                     args.radial[4], args.radial[5], args.radial[6], args.radial[7],
                                     args.radial[8], args.radial[9], args.radial[10], args.radial[11],
                                     args.tangential[0], args.tangential[1], args.tangential[2], args.tangential[3],
                                     args.tangential[4], args.tangential[5],
                                     handle->tile_bounds_buf.raw_buffer(),
                                     args.center_x, args.center_y,
                                     args.inv_radius_x, args.inv_shift_x,
                                     args.inv_radius_y, args.inv_shift_y,
                                     args.radius_x, args.radius_y,
                                     static_cast<int32_t>(grid.tile_width),
                                     static_cast<int32_t>(grid.tile_height),
                                     normalizeCfaPhase(red_x),
                                     normalizeCfaPhase(red_y),
                                     width, height,
                                     static_cast<int32_t>(t.x_min), static_cast<int32_t>(t.x_max),
                                     static_cast<int32_t>(t.y_min), static_cast<int32_t>(t.y_max),
                                     crops[0]);
        });
    }
    if (result != 0) {
        return nullptr;
    }
    return handle.release();
}

halide_buffer_t* dng_stage3_device_buffer(DngStage3DeviceHandle* handle) {
    if (!handle) return nullptr;
    return handle->warp_steps.empty() ? handle->dst_buf.raw_buffer()
                                      : handle->warp_steps.back().output.raw_buffer();
}

bool dng_stage3_device_apply_warp(DngStage3DeviceHandle* handle,
                                  const dng_opcode_WarpRectilinear& opcode,
                                  double pixel_aspect_ratio,
                                  dng_image* host_source) {
    const halide_device_interface_t* device_interface = dng_halide_gpu_device_interface();
    if (!handle || device_interface == nullptr) {
        return false;
    }
    WarpRectilinearParams params;
    if (!extractWarpRectilinearParams(opcode, pixel_aspect_ratio, params)) {
        return false;
    }

    DeviceWarpStep& step = handle->warp_steps.emplace_back();
    halide_buffer_t* source = nullptr;
    if (host_source != nullptr) {
        uint32_t host_width = 0, host_height = 0, host_planes = 0;
        if (!imageToInterleaved(host_source, step.host_source_data, host_width, host_height,
                                host_planes) ||
            host_planes != 3) {
            return false;
        }
        step.host_source = Buffer<uint16_t>::make_interleaved(
            step.host_source_data.data(), static_cast<int>(host_width),
            static_cast<int>(host_height), 3);
        step.host_source.set_host_dirty();
        ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kHostToDevice,
                                step.host_source.size_in_bytes());
        source = step.host_source.raw_buffer();
    } else {
        source = handle->warp_steps.size() == 1
                     ? handle->dst_buf.raw_buffer()
                     : std::prev(handle->warp_steps.end(), 2)->output.raw_buffer();
    }
    const int width = source->dim[0].extent;
    const int height = source->dim[1].extent;

    const WarpRuntimeParams runtime = buildRuntimeParams(width, height, params);
    step.tile_grid = buildTileClippingGrid(width, height, 3, runtime, params);
    WarpKernelArguments args;
    if (!buildWarpKernelArguments(width, height, runtime, params, args)) {
        return false;
    }
    step.tile_bounds_buf = Buffer<int32_t>(step.tile_grid.bounds.data(), 4,
                                           step.tile_grid.tiles_x, step.tile_grid.tiles_y);
    step.tile_bounds_buf.set_host_dirty();
    step.output = Buffer<uint16_t>::make_interleaved(nullptr, width, height, 3);
    if (step.output.device_malloc(device_interface) != 0) {
        return false;
    }

    ceyx::GpuSegmentRequest request =
        ceyx::stage3_segment_request("rectilinear_warp", step.output.raw_buffer());
    request.segmented.push_back(
        {source, ceyx::GpuBindingRole::kInput, [&](const ceyx::GpuRect& tile) {
             // Full rows: the kernel clamps columns to the source buffer's bounds.
             const WarpTapRect t = warpTapRect(step.tile_grid, tile, width, height);
             return ceyx::GpuRect{0, t.y_min, width, t.y_max + 1};
         }});
    request.fixed.push_back(step.tile_bounds_buf.raw_buffer());
    return ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect&,
                                                halide_buffer_t* const* crops) {
        return rectilinear_warp(crops[1],
                                args.radial[0], args.radial[1], args.radial[2], args.radial[3],
                                args.radial[4], args.radial[5], args.radial[6], args.radial[7],
                                args.radial[8], args.radial[9], args.radial[10], args.radial[11],
                                args.tangential[0], args.tangential[1], args.tangential[2], args.tangential[3],
                                args.tangential[4], args.tangential[5],
                                step.tile_bounds_buf.raw_buffer(),
                                args.center_x, args.center_y,
                                args.inv_radius_x, args.inv_shift_x,
                                args.inv_radius_y, args.inv_shift_y,
                                args.radius_x, args.radius_y,
                                static_cast<int32_t>(step.tile_grid.tile_width),
                                static_cast<int32_t>(step.tile_grid.tile_height),
                                crops[0]);
    }) == 0;
}

bool dng_stage3_device_copy_to_host(DngStage3DeviceHandle* handle,
                                    uint16_t* dst_interleaved_rgb,
                                    int32_t row_step_elements) {
    if (!handle || !dst_interleaved_rgb) {
        return false;
    }
    halide_buffer_t* stage3 = dng_stage3_device_buffer(handle);
    const int width = stage3->dim[0].extent;
    const int height = stage3->dim[1].extent;
    if (row_step_elements < width * 3) {
        return false;
    }
    halide_dimension_t shape[3] = {
        {0, width, 3, 0},
        {0, height, row_step_elements, 0},
        {0, 3, 1, 0},
    };
    Buffer<uint16_t> host_view(dst_interleaved_rgb, 3, shape);
    if (halide_buffer_copy(nullptr, stage3, nullptr, host_view.raw_buffer()) != 0) {
        return false;
    }
    ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kDeviceToHost, host_view.size_in_bytes());
    return true;
}

void dng_stage3_device_release(DngStage3DeviceHandle* handle) {
    delete handle;
}
