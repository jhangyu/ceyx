#include "dng_warp_halide.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "HalideBuffer.h"
#include "dng_cfa_demosaic.h"
#include "dng_cfa_demosaic_f32.h"
#include "dng_cfa_demosaic_period2.h"
#include "dng_cfa_demosaic_period2_f32.h"
#include "dng_cfa_demosaic_period6.h"
#include "dng_cfa_demosaic_period6_f32.h"
#include "dng_cfa_interpolation_table.h"
#include "dng_demosaic_bilinear.h"
#include "dng_demosaic_bilinear_f32.h"
#include "dng_demosaic_warp.h"
#include "dng_demosaic_warp_f32.h"
#include "../../third_party/fdlibm/ceyx_fdlibm.h"
#include "dng_halide_device.h"
#include "dng_sdk_tile_extent.h"
#include "dng_warp_position_bound.h"
#include "dng_warp_sdk_geometry.h"
#include "gpu_transfer_counters.h"
#include "raw_persistent_device_arena.h"
#include "stage3_segment_request.h"

#include <dng_host.h>
#include <dng_lens_correction.h>
#include <dng_memory.h>
#include <dng_negative.h>
#include <dng_pixel_buffer.h>
#include <dng_rect.h>
#include <dng_resample.h>
#include <dng_utils.h>

// This file is compiled with -ffp-contract=off (cmake/pipeline.cmake), like
// the DNG SDK: the real64 code below repeats SDK arithmetic operation by
// operation, so it must round exactly where the SDK rounds.

namespace {

using Halide::Runtime::Buffer;
namespace ew = ceyx_exact_warp;

// CFA phase normalization: red_x / red_y are the column / row parity of the
// red CFA site (see dng_mosaic_halide.h). Anything outside {0,1} is a caller
// bug; clamp to the RGGB default rather than feeding the kernel garbage.
inline int normalizeCfaPhase(int v) {
    return (v == 1) ? 1 : 0;
}

// SDK dng_warp_params_fisheye::EvaluateRatio (with Evaluate), operation by
// operation.
real64 sdkFisheyeRatio(const real64* k, real64 rr) {
    if (rr < ew::kFisheyeRatioEpsilon) {
        return 1.0;
    }
    const real64 r = sqrt(rr);
    const real64 t = ceyx_fdlibm_atan(r);
    const real64 t2 = t * t;
    return t * (k[0] + t2 * (k[1] + t2 * (k[2] + t2 * k[3]))) / r;
}

// SDK dng_filter_warp::GetSrcPixelPosition with the rectilinear
// EvaluateRatio / EvaluateTangential, or the fisheye EvaluateRatio (radial
// only), operation by operation.
dng_point_real64 sdkSrcPixelPosition(const SdkWarpGeometry& g, WarpLensModel model, real64 dst_v, real64 dst_h,
                                     int plane) {
    const SdkWarpAxisTerms row = sdkWarpRowTerms(g, dst_v);
    const SdkWarpAxisTerms column = sdkWarpColumnTerms(g, dst_h);
    const real64 diff_v = row.diff;
    const real64 diff_h = column.diff;
    const real64 norm_v = row.norm;
    const real64 norm_h = column.norm;
    const real64 scaled_v = row.scaled;
    const real64 scaled_h = column.scaled;
    const real64 sqr_v = row.sqr;
    const real64 sqr_h = column.sqr;
    const real64 rr = Min_real64(sqr_v + sqr_h, 1.0);
    const real64* k = g.rad[plane];
    const real64 kt0 = g.tan[plane][0];
    const real64 kt1 = g.tan[plane][1];
    real64 d_h;
    real64 d_v;
    if (g.tan_nop) {
        const real64 ratio = model == WarpLensModel::kFisheye
                                 ? sdkFisheyeRatio(k, rr)
                                 : k[0] + rr * (k[1] + rr * (k[2] + rr * k[3]));
        d_h = diff_h * ratio;
        d_v = diff_v * ratio;
    } else {
        const real64 tan_v = kt0 * (rr + 2.0 * sqr_v) + (2.0 * kt1 * scaled_h * scaled_v);
        const real64 tan_h = kt1 * (rr + 2.0 * sqr_h) + (2.0 * kt0 * scaled_h * scaled_v);
        if (g.rad_nop) {
            d_h = diff_h + (g.norm_radius * tan_h);
            d_v = diff_v + (g.norm_radius * tan_v * g.pixel_scale_v_inv);
        } else {
            const real64 ratio = k[0] + rr * (k[1] + rr * (k[2] + rr * k[3]));
            d_h = g.norm_radius * (norm_h * ratio + tan_h);
            d_v = g.norm_radius * (norm_v * ratio + tan_v * g.pixel_scale_v_inv);
        }
    }
    return dng_point_real64(g.center_v + d_v, g.center_h + d_h);
}

}  // namespace

// Per SDK tile (anchored at the bounds' top-left, SDK dng_tile_iterator), the
// clip window of ProcessArea in buffer coordinates:
// [hMin, hMax] x [vMin, vMax] of the first tap (after the resample offset).
// External linkage, as ExactWarpInputs (which holds one) has.
struct TileClippingGrid {
    int tile_width = 1;
    int tile_height = 1;
    int tiles_x = 1;
    int tiles_y = 1;
    std::vector<int32_t> bounds;  // [kind(4), tile_x, tile_y]: hMin, hMax, vMin, vMax

    int32_t get(int kind, int tx, int ty) const {
        const size_t idx = static_cast<size_t>(kind) +
                           4u * (static_cast<size_t>(tx) + static_cast<size_t>(tiles_x) * ty);
        return bounds[idx];
    }
};

namespace {

// SDK dng_filter_warp::SrcArea of each tile, then ProcessArea's
// hMin = srcArea.l, hMax = srcArea.r - wCount - 1 (same for v).
TileClippingGrid buildTileClippingGrid(const SdkWarpGeometry& g, WarpLensModel model, int distinct_planes) {
    const int width = g.bounds.W();
    const int height = g.bounds.H();
    TileClippingGrid grid;
    grid.tile_width = computeSdkTileExtent(width);
    grid.tile_height = computeSdkTileExtent(height);
    grid.tiles_x = std::max(1, (width + grid.tile_width - 1) / grid.tile_width);
    grid.tiles_y = std::max(1, (height + grid.tile_height - 1) / grid.tile_height);
    grid.bounds.assign(static_cast<size_t>(4 * grid.tiles_x * grid.tiles_y), 0);

    // Each row of tiles writes only its own bounds entries, so the rows run on
    // separate threads (a 60 MP frame evaluates millions of edge positions).
    const auto build_tile_row = [&](int ty) {
        const int32 t = g.bounds.t + ty * grid.tile_height;
        const int32 b = std::min(g.bounds.b, t + grid.tile_height);
        for (int tx = 0; tx < grid.tiles_x; ++tx) {
            const int32 l = g.bounds.l + tx * grid.tile_width;
            const int32 r = std::min(g.bounds.r, l + grid.tile_width);
            int32 x_min = std::numeric_limits<int32>::max();
            int32 x_max = std::numeric_limits<int32>::min();
            int32 y_min = std::numeric_limits<int32>::max();
            int32 y_max = std::numeric_limits<int32>::min();
            // Planes with the same parameters give the same positions.
            for (int plane = 0; plane < distinct_planes; ++plane) {
                for (int32 c = l; c < r; ++c) {
                    y_min = Min_int32(y_min, static_cast<int32>(floor(
                                                 sdkSrcPixelPosition(g, model, t, c, plane).v)));
                    y_max = Max_int32(y_max, static_cast<int32>(ceil(
                                                 sdkSrcPixelPosition(g, model, b - 1, c, plane).v)));
                }
                for (int32 row = t; row < b; ++row) {
                    x_min = Min_int32(x_min, static_cast<int32>(floor(
                                                 sdkSrcPixelPosition(g, model, row, l, plane).h)));
                    x_max = Max_int32(x_max, static_cast<int32>(ceil(
                                                 sdkSrcPixelPosition(g, model, row, r - 1, plane).h)));
                }
            }
            // srcArea = [min - radius, max + radius + 1); hMax = srcArea.r - taps - 1.
            const size_t base = 4u * (static_cast<size_t>(tx) + static_cast<size_t>(grid.tiles_x) * ty);
            grid.bounds[base + 0] = x_min - ew::kRadius - g.bounds.l;
            grid.bounds[base + 1] = x_max + ew::kRadius + 1 - ew::kTaps - 1 - g.bounds.l;
            grid.bounds[base + 2] = y_min - ew::kRadius - g.bounds.t;
            grid.bounds[base + 3] = y_max + ew::kRadius + 1 - ew::kTaps - 1 - g.bounds.t;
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

void putDouble(real64 value, uint32_t* words) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    words[0] = static_cast<uint32_t>(bits >> 32);
    words[1] = static_cast<uint32_t>(bits);
}

// A real64 as a canonical double-f32 (dng_warp_position_bound.h): h = (real32) d,
// l = (real32) (d - h), then hi = h + l, lo = l - (hi - h) (Fast2Sum), as float bits.
void putDoubleWord(real64 value, uint32_t* words) {
    const float h = static_cast<float>(value);
    const float l = static_cast<float>(value - static_cast<real64>(h));
    const float hi = h + l;
    const float lo = l - (hi - h);
    std::memcpy(&words[0], &hi, sizeof(hi));
    std::memcpy(&words[1], &lo, sizeof(lo));
}

void putFloat(float value, uint32_t* word) {
    std::memcpy(word, &value, sizeof(value));
}

float roundUpToFloat(real64 value) {
    const float f = static_cast<float>(value);
    return static_cast<real64>(f) < value ? std::nextafter(f, INFINITY) : f;
}

float roundDownToFloat(real64 value) {
    const float f = static_cast<float>(value);
    return static_cast<real64>(f) > value ? std::nextafter(f, -INFINITY) : f;
}

// The SDK's bicubic dng_resample_weights_2d (dng_filter_warp::Initialize),
// built by the SDK itself, as float bits in kernel order. Never changes.
const std::vector<uint32_t>& sdkBicubicWeights() {
    static const std::vector<uint32_t>* table = [] {
        dng_resample_weights_2d weights;
        weights.Initialize(dng_resample_bicubic::Get(), gDefaultDNGMemoryAllocator);
        constexpr int kWeightsPerPhase = ew::kTaps * ew::kTaps;
        auto* out = new std::vector<uint32_t>(ew::kSubsamples * ew::kSubsamples * kWeightsPerPhase);
        for (int v = 0; v < ew::kSubsamples; ++v) {
            for (int h = 0; h < ew::kSubsamples; ++h) {
                const real32* w = weights.Weights32(dng_point(v, h));
                std::memcpy(out->data() + (v * ew::kSubsamples + h) * kWeightsPerPhase, w,
                            sizeof(real32) * kWeightsPerPhase);
            }
        }
        return out;
    }();
    return *table;
}

real32 wordToFloat(uint32_t word) {
    real32 value;
    std::memcpy(&value, &word, sizeof(value));
    return value;
}

uint32_t floatToWord(real32 value) {
    uint32_t word;
    std::memcpy(&word, &value, sizeof(word));
    return word;
}

// The kernels' closed-form K and S (dng_warp_halide.h) against the SDK: every
// K against the SDK's (real32) Evaluate, then every weight word rebuilt from
// them in the kernels' order, RN(RN(K[h][j] * K[v][i]) * S), against the
// SDK's own table. Runs once; a mismatch aborts, naming the first differing
// word.
void verifyBicubicWeightFormula() {
    static const bool verified = [] {
        const dng_resample_function& kernel = dng_resample_bicubic::Get();
        const real32 numerator_scale = std::ldexp(1.0f, -ew::kTapNumeratorShift);
        real32 taps[ew::kSubsamples][ew::kTaps];
        for (int fract = 0; fract < ew::kSubsamples; ++fract) {
            const real64 fraction = fract * (1.0 / static_cast<real64>(ew::kSubsamples));
            for (int tap = 0; tap < ew::kTaps; ++tap) {
                taps[fract][tap] = static_cast<real32>(ew::bicubicTapNumerator<int32_t>(fract, tap)) * numerator_scale;
                const real32 sdk_tap =
                    static_cast<real32>(kernel.Evaluate(static_cast<real64>(tap + ew::kTapOffset) - fraction));
                if (floatToWord(taps[fract][tap]) != floatToWord(sdk_tap)) {
                    std::fprintf(stderr,
                                 "[Warp] FATAL: closed-form bicubic tap (fraction %d, tap %d) is 0x%08x, the SDK "
                                 "Evaluate gives 0x%08x\n",
                                 fract, tap, floatToWord(taps[fract][tap]), floatToWord(sdk_tap));
                    std::abort();
                }
            }
        }
        const std::vector<uint32_t>& expected = sdkBicubicWeights();
        const auto minimum = [](int32_t a, int32_t b) { return std::min(a, b); };
        int checked = 0;
        for (int v = 0; v < ew::kSubsamples; ++v) {
            for (int h = 0; h < ew::kSubsamples; ++h) {
                const real32 scale = ew::bicubicScaleIsReduced(ew::bicubicScaleKey<int32_t>(v, h, minimum))
                                         ? wordToFloat(ew::kReducedScaleBits)
                                         : 1.0f;
                for (int row = 0; row < ew::kTaps; ++row) {
                    for (int column = 0; column < ew::kTaps; ++column) {
                        const real32 unscaled = taps[h][column] * taps[v][row];
                        const real32 rebuilt = unscaled * scale;
                        const uint32_t actual = floatToWord(rebuilt);
                        const int index = ((v * ew::kSubsamples + h) * ew::kTaps + row) * ew::kTaps + column;
                        if (actual != expected[index]) {
                            std::fprintf(stderr,
                                         "[Warp] FATAL: closed-form bicubic weight word %d (phase v=%d h=%d row=%d "
                                         "column=%d) is 0x%08x, the SDK table has 0x%08x\n",
                                         index, v, h, row, column, actual, expected[index]);
                            std::abort();
                        }
                        ++checked;
                    }
                }
            }
        }
        std::fprintf(stderr,
                     "[Warp] closed-form bicubic weights: %d of %d taps equal the SDK Evaluate, %d of %zu words "
                     "equal the SDK table\n",
                     ew::kSubsamples * ew::kTaps, ew::kSubsamples * ew::kTaps, checked, expected.size());
        return true;
    }();
    (void)verified;
}

}  // namespace

// Everything the exact warp kernels read besides the image. Kernels run
// asynchronously, so its owner keeps it alive until the GPU is done.
struct ExactWarpInputs {
    TileClippingGrid grid;
    int width = 0;   // the warped image's extent (SDK bounds W x H)
    int height = 0;
    uint32_t param_words[ew::kParamWords] = {};
    int32_t mode = ew::kModeBoth;
    std::vector<uint32_t> row_words;
    std::vector<uint32_t> col_words;
    Buffer<int32_t> tile_bounds_buf;
    Buffer<uint32_t> param_buf;
    Buffer<uint32_t> row_buf;
    Buffer<uint32_t> col_buf;
};

namespace {

// Index of the SDK clip tile holding output coordinate `coord` (clamped, so a
// coordinate past the last tile uses it).
int clipTileIndex(int64_t coord, int tile_extent, int tile_count) {
    return static_cast<int>(std::clamp<int64_t>(coord / std::max(tile_extent, 1), 0, tile_count - 1));
}

}  // namespace

// The kernel inputs for a warp of an image with SDK bounds `bounds`. The
// per-row and per-column terms of GetSrcPixelPosition are computed here, by
// the SDK's operations, so the kernel does only the per-pixel ones.
std::shared_ptr<ExactWarpInputs> buildExactWarpInputs(const dng_rect& bounds,
                                                      const WarpRectilinearParams& params) {
    auto in = std::make_shared<ExactWarpInputs>();
    const SdkWarpGeometry g = buildSdkWarpGeometry(bounds, params);
    in->grid = buildTileClippingGrid(g, params.model, params.planes == 1 ? 1 : ew::kChannels);
    // The kernel's packed taps (kPackedWholeLimit) need the bounds and every
    // clip window, in image coordinates, within +-kPackedImageLimit.
    const auto outside_packed_range = [](int64_t v) {
        return v < -static_cast<int64_t>(ew::kPackedImageLimit) || v > ew::kPackedImageLimit;
    };
    for (int64_t v : {int64_t{bounds.l}, int64_t{bounds.r}, int64_t{bounds.t}, int64_t{bounds.b}}) {
        if (outside_packed_range(v)) {
            std::fprintf(stderr, "[Warp] exact warp bound %lld is outside +-%d (bounds t=%d l=%d b=%d r=%d)\n",
                         static_cast<long long>(v), ew::kPackedImageLimit, bounds.t, bounds.l, bounds.b,
                         bounds.r);
            return nullptr;
        }
    }
    for (size_t i = 0; i < in->grid.bounds.size(); ++i) {
        // Entries 0, 1 are columns (offset l), 2, 3 rows (offset t).
        const int64_t origin = (i % 4) < 2 ? bounds.l : bounds.t;
        const int64_t v = static_cast<int64_t>(in->grid.bounds[i]) + origin;
        if (outside_packed_range(v)) {
            std::fprintf(stderr, "[Warp] exact warp clip window bound %lld (entry %zu) is outside +-%d\n",
                         static_cast<long long>(v), i, ew::kPackedImageLimit);
            return nullptr;
        }
    }
    in->mode = g.tan_nop ? ew::kModeRadial : g.rad_nop ? ew::kModeTangential : ew::kModeBoth;
    for (int c = 0; c < ew::kChannels; ++c) {
        const real64 values[ew::kPlaneDoubles] = {g.rad[c][0], g.rad[c][1], g.rad[c][2], g.rad[c][3],
                                                  g.tan[c][0], g.tan[c][1],
                                                  2.0 * g.tan[c][0], 2.0 * g.tan[c][1]};
        for (int i = 0; i < ew::kPlaneDoubles; ++i) {
            putDouble(values[i], in->param_words + c * ew::kPlaneWords + 2 * i);
        }
    }
    const real64 globals[ew::kGlobalDoubles] = {g.center_h, g.center_v, g.norm_radius,
                                                g.pixel_scale_v_inv};
    for (int i = 0; i < ew::kGlobalDoubles; ++i) {
        putDouble(globals[i], in->param_words + ew::kGlobalWordOffset + 2 * i);
    }
    // The double-f32 fast path: its inputs, then the in-bin fraction
    // thresholds of the proved bound B (df32_fast_position.h bin()):
    // low >= 32 B + 2^-22, high <= 1 - 32 B - 2^-22.
    for (int c = 0; c < ew::kChannels; ++c) {
        for (int i = 0; i < 4; ++i) {
            putDoubleWord(g.rad[c][i], in->param_words + ew::kFastWordOffset + c * ew::kFastPlaneWords + 2 * i);
        }
    }
    putDoubleWord(g.center_h, in->param_words + ew::kFastCenterWord);
    putDoubleWord(g.center_v, in->param_words + ew::kFastCenterWord + 2);
    // The fast path and its position bound evaluate the rectilinear ratio
    // K0 + rr * (K1 + rr * (K2 + rr * K3)) (SDK dng_lens_correction.cpp:429-437).
    // The fisheye ratio is atan (r) * poly (atan (r)^2) / r (:813-847), which
    // that proof does not cover, and a (1, 0, 0, 0) fisheye plane is no
    // identity (atan (r) / r != 1). So a fisheye warp has the switch off and
    // no identity plane; every pixel runs the real64 path.
    const bool fisheye = params.model == WarpLensModel::kFisheye;
    const WarpPositionBound position_bound =
        fisheye ? WarpPositionBound{} : computeWarpPositionBound(params, bounds);
    const real64 bin_margin = 32.0 * static_cast<real64>(position_bound.bound_in_pixels) + std::ldexp(1.0, -22);
    putFloat(roundUpToFloat(bin_margin), in->param_words + ew::kFastLowWord);
    putFloat(roundDownToFloat(1.0 - bin_margin), in->param_words + ew::kFastHighWord);
    in->param_words[ew::kFastAllowedWord] = position_bound.fast_path_allowed ? 1u : 0u;
    // floor (32 * sPos) of sPos = center (diff = 0) when ProcessArea's bin is
    // (sInt << 5) | sFct, i.e. sPos >= 0; 32 * center is exact.
    constexpr real64 kCenterBinLimit = 1048576.0;  // 2^20: 32 * sPos stays an exact int32
    for (int axis = 0; axis < 2; ++axis) {
        const real64 center = axis == 0 ? g.center_h : g.center_v;
        const int32_t bin =
            center >= 0.0 && center < kCenterBinLimit ? static_cast<int32_t>(std::floor(32.0 * center)) : -1;
        std::memcpy(&in->param_words[ew::kFastCenterBinWord + axis], &bin, sizeof(bin));
    }
    // Identity planes, radial coefficients (1, 0, 0, 0): for any finite
    // rr in [0, 1] the SDK's ratio is 1 + rr * (0 + rr * (0 + rr * 0)) = 1
    // exactly (every product with 0 is +0, 0 + 0 = 0, 1 + 0 = 1), so
    // dSrc = diff * 1 = diff and sPos = center + diff, one real64 add that
    // depends on the row (v) or column (h) only. identityBin repeats that add
    // and ProcessArea's decomposition here; the kernel uses it only in the
    // radial kernel (fIsTanNOP on every plane).
    for (int c = 0; c < ew::kChannels; ++c) {
        const bool identity = !fisheye && g.rad[c][0] == 1.0 && g.rad[c][1] == 0.0 && g.rad[c][2] == 0.0 && g.rad[c][3] == 0.0;
        in->param_words[ew::kFastIdentityWord + c] = identity ? 1u : 0u;
    }
    const auto identityBin = [&](real64 center, real64 diff) {
        const real64 position = center + diff;
        if (!(position >= 0.0 && position < kCenterBinLimit)) {
            return uint32_t{0xFFFFFFFFu};  // -1: the kernel falls back
        }
        const int32_t whole = static_cast<int32_t>(std::floor(position));
        const int32_t fraction = static_cast<int32_t>((position - static_cast<real64>(whole)) * 32.0);
        return static_cast<uint32_t>(whole * ew::kSubsamples + fraction);
    };

    const int width = bounds.W();
    const int height = bounds.H();
    in->width = width;
    in->height = height;
    in->row_words.resize(static_cast<size_t>(height) * ew::kRowWords);
    for (int y = 0; y < height; ++y) {
        const SdkWarpAxisTerms t = sdkWarpRowTerms(g, static_cast<real64>(bounds.t + y));
        const real64 values[ew::kRowDoubles] = {t.diff, t.norm, t.scaled, t.sqr, 2.0 * t.sqr};
        for (int i = 0; i < ew::kRowDoubles; ++i) {
            putDouble(values[i], in->row_words.data() + static_cast<size_t>(y) * ew::kRowWords + 2 * i);
        }
        in->row_words[static_cast<size_t>(y) * ew::kRowWords + ew::kRowTileWord] =
            clipTileIndex(y, in->grid.tile_height, in->grid.tiles_y);
        putDoubleWord(t.diff, in->row_words.data() + static_cast<size_t>(y) * ew::kRowWords + ew::kRowFastWord);
        putDoubleWord(t.sqr, in->row_words.data() + static_cast<size_t>(y) * ew::kRowWords + ew::kRowFastWord + 2);
        in->row_words[static_cast<size_t>(y) * ew::kRowWords + ew::kRowIdentityBinWord] = identityBin(g.center_v, t.diff);
    }
    in->col_words.resize(static_cast<size_t>(width) * ew::kColWords);
    for (int x = 0; x < width; ++x) {
        const SdkWarpAxisTerms t = sdkWarpColumnTerms(g, static_cast<real64>(bounds.l + x));
        const real64 values[ew::kColDoubles] = {t.diff, t.norm, t.sqr, 2.0 * t.sqr};
        for (int i = 0; i < ew::kColDoubles; ++i) {
            putDouble(values[i], in->col_words.data() + static_cast<size_t>(x) * ew::kColWords + 2 * i);
        }
        in->col_words[static_cast<size_t>(x) * ew::kColWords + ew::kColTileWord] =
            clipTileIndex(x, in->grid.tile_width, in->grid.tiles_x);
        putDoubleWord(t.diff, in->col_words.data() + static_cast<size_t>(x) * ew::kColWords + ew::kColFastWord);
        putDoubleWord(t.sqr, in->col_words.data() + static_cast<size_t>(x) * ew::kColWords + ew::kColFastWord + 2);
        in->col_words[static_cast<size_t>(x) * ew::kColWords + ew::kColIdentityBinWord] = identityBin(g.center_h, t.diff);
    }

    verifyBicubicWeightFormula();
    in->tile_bounds_buf = Buffer<int32_t>(in->grid.bounds.data(), 4, in->grid.tiles_x, in->grid.tiles_y);
    in->param_buf = Buffer<uint32_t>(in->param_words, ew::kParamWords);
    in->row_buf = Buffer<uint32_t>(in->row_words.data(), ew::kRowWords, height);
    in->col_buf = Buffer<uint32_t>(in->col_words.data(), ew::kColWords, width);
    for (Buffer<uint32_t>* b : {&in->param_buf, &in->row_buf, &in->col_buf}) {
        b->set_host_dirty();
    }
    in->tile_bounds_buf.set_host_dirty();
    return in;
}

void exactWarpDeviceBufferSizes(const dng_rect& bounds, const WarpRectilinearParams& params,
                                std::vector<uint64_t>& sizes) {
    // The four buffers buildExactWarpInputs binds, at its extents.
    const SdkWarpGeometry g = buildSdkWarpGeometry(bounds, params);
    const TileClippingGrid grid = buildTileClippingGrid(g, params.model, params.planes == 1 ? 1 : ew::kChannels);
    sizes.push_back(sizeof(int32_t) * 4 * static_cast<uint64_t>(grid.tiles_x) * grid.tiles_y);
    sizes.push_back(sizeof(uint32_t) * ew::kParamWords);
    sizes.push_back(sizeof(uint32_t) * ew::kRowWords * static_cast<uint64_t>(bounds.H()));
    sizes.push_back(sizeof(uint32_t) * ew::kColWords * static_cast<uint64_t>(bounds.W()));
}

namespace {

// Inclusive source rect the bicubic taps of output tile `tile` read: the union,
// over the SDK clipping tiles the output tile meets, of
// [min_base, max_base + 3] per axis (taps base..base+3 of a base clamped to
// the tile's clip window), clamped into the image. Clamping
// the ends (rather than intersecting) keeps the rect non-empty and makes the
// kernel's clamp to it equal its clamp to the whole image.
struct WarpTapRect {
    int64_t x_min, x_max, y_min, y_max;
};

constexpr int kBicubicLastTap = ew::kTaps - 1;

WarpTapRect warpTapRect(const TileClippingGrid& grid, const ceyx::GpuRect& tile,
                        int64_t width, int64_t height) {
    const int tx0 = clipTileIndex(tile.x0, grid.tile_width, grid.tiles_x);
    const int tx1 = clipTileIndex(tile.x1 - 1, grid.tile_width, grid.tiles_x);
    const int ty0 = clipTileIndex(tile.y0, grid.tile_height, grid.tiles_y);
    const int ty1 = clipTileIndex(tile.y1 - 1, grid.tile_height, grid.tiles_y);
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

// The kernels reading a demosaiced frame materialize the tap region with
// align_bounds(x/y, 8, 0) (ExactWarpDemosaicFrame::schedule_frame in
// generators/dng_halide_utils.h).
constexpr int64_t kDemosaicWarpFrameAlign = 8;
// The demosaiced frame is RGB: three channels of the mosaic's element type.
constexpr int64_t kStage3ChannelCount = 3;

int64_t roundUpToFrameAlign(int64_t n) {
    return (n + kDemosaicWarpFrameAlign - 1) / kDemosaicWarpFrameAlign * kDemosaicWarpFrameAlign;
}

}  // namespace

void addExactWarpFixedBindings(ceyx::GpuSegmentRequest& request, ExactWarpInputs& inputs) {
    for (halide_buffer_t* binding : {inputs.tile_bounds_buf.raw_buffer(), inputs.param_buf.raw_buffer(),
                                     inputs.row_buf.raw_buffer(),
                                     inputs.col_buf.raw_buffer()}) {
        request.fixed.push_back(binding);
    }
}

ExactWarpTapRegion exactWarpTapRegion(const ExactWarpInputs& inputs, const ceyx::GpuRect& region) {
    // The whole frame for an unsegmented whole-frame dispatch, so it is the
    // kernel call the two-stage route has always made.
    if (isWholeFrame(region, inputs.width, inputs.height)) {
        return {0, static_cast<int32_t>(inputs.width - 1), 0, static_cast<int32_t>(inputs.height - 1)};
    }
    return exactWarpTileTapRegion(inputs, region);
}

ExactWarpTapRegion exactWarpTileTapRegion(const ExactWarpInputs& inputs, const ceyx::GpuRect& tile) {
    const WarpTapRect tap_rect = warpTapRect(inputs.grid, tile, inputs.width, inputs.height);
    return {static_cast<int32_t>(tap_rect.x_min), static_cast<int32_t>(tap_rect.x_max),
            static_cast<int32_t>(tap_rect.y_min), static_cast<int32_t>(tap_rect.y_max)};
}

ceyx::GpuRect exactWarpDemosaicFrame(const ExactWarpTapRegion& taps) {
    return ceyx::GpuRect{taps.x_min, taps.y_min,
                         taps.x_min + roundUpToFrameAlign(int64_t{taps.x_max} - taps.x_min + 1),
                         taps.y_min + roundUpToFrameAlign(int64_t{taps.y_max} - taps.y_min + 1)};
}

uint64_t exactWarpDemosaicFrameBytes(const ExactWarpTapRegion& taps, uint32_t mosaic_element_bytes) {
    const ceyx::GpuRect frame = exactWarpDemosaicFrame(taps);
    return static_cast<uint64_t>((frame.x1 - frame.x0) * (frame.y1 - frame.y0) * kStage3ChannelCount *
                                 int64_t{mosaic_element_bytes});
}

ExactWarpKernelArguments exactWarpKernelArguments(ExactWarpInputs& inputs) {
    return {inputs.param_buf.raw_buffer(), inputs.mode, inputs.row_buf.raw_buffer(),
            inputs.col_buf.raw_buffer(), inputs.tile_bounds_buf.raw_buffer()};
}

// The Stage3 output lives only on the device: host == nullptr, bound to the
// lane arena region or allocated here, detached or freed when the handle is
// released (or earlier by the Stage4 runner,
// which frees a consumed source; the Buffer then sees device == 0).
struct DngStage3DeviceHandle {
    std::shared_ptr<ExactWarpInputs> warp_inputs;
    // Declared before its binding, so the binding detaches first. Element
    // type = the mosaic's (uint16 or float32).
    Buffer<> dst_buf;
    std::optional<ceyx::RawDeviceArenaRegionBinding> dst_binding;
    // The table-driven demosaic's inputs: a copy of the caller's table and
    // the generator buffers over it (taps, counts).
    DngCfaInterpolationTable table;
    DngCfaKernelTaps kernel_taps;
    Buffer<int32_t> taps_buf;
    Buffer<int32_t> counts_buf;
};

namespace {

// The period-2 archives take the 64 table scalars as leading arguments (generator input
// `table_scalars`, an Input<int32_t[]> of DngCfaKernelTaps::kPeriodTwoScalars), then the
// period-0 argument list.
template <typename Kernel, size_t... Index>
int callPeriodTwoKernel(Kernel kernel, const int32_t* scalars, halide_buffer_t* mosaic, halide_buffer_t* taps,
                        halide_buffer_t* counts, int32_t columns, int32_t rows, int32_t width, int32_t height,
                        halide_buffer_t* output, std::index_sequence<Index...>) {
    return kernel(scalars[Index]..., mosaic, taps, counts, columns, rows, width, height, output);
}

// True when the element type is float32 (the _f32 kernels), false for uint16.
bool isFloat32(halide_type_t type) {
    return type.code == halide_type_float && type.bits == 32;
}

// True when `mosaic` is what the Stage3 kernels read: a non-empty 2-D uint16
// or float32 buffer with a device allocation; otherwise a stderr line names
// what it is.
bool isDeviceMosaic(const halide_buffer_t* mosaic, const char* entry) {
    if (mosaic == nullptr) {
        std::fprintf(stderr, "[Stage3] %s: expected a 2-D uint16 or float32 device mosaic, got null\n",
                     entry);
        return false;
    }
    const bool uint16 = mosaic->type.code == halide_type_uint && mosaic->type.bits == 16;
    if (mosaic->dimensions == 2 && (uint16 || isFloat32(mosaic->type)) && mosaic->dim[0].extent > 0 &&
        mosaic->dim[1].extent > 0 && mosaic->device != 0) {
        return true;
    }
    std::fprintf(stderr,
                 "[Stage3] %s: expected a 2-D uint16 or float32 device mosaic with non-empty extents, got "
                 "dimensions=%d type code=%d bits=%d extents=%dx%d device=%s\n",
                 entry, mosaic->dimensions, static_cast<int>(mosaic->type.code),
                 static_cast<int>(mosaic->type.bits),
                 mosaic->dimensions > 0 ? mosaic->dim[0].extent : 0,
                 mosaic->dimensions > 1 ? mosaic->dim[1].extent : 0,
                 mosaic->device != 0 ? "yes" : "none");
    return false;
}

// The fields both SDK warp parameter sets (dng_warp_params_rectilinear,
// dng_warp_params_fisheye) give the exact warp: plane count, centre, the
// negative's pixel aspect ratio and the four radial coefficients per plane.
template <typename SdkWarpParams>
WarpRectilinearParams commonWarpParams(const SdkWarpParams& warp, const dng_negative& negative) {
    WarpRectilinearParams params{};
    static_assert(sizeof(params.rad_params64) / sizeof(params.rad_params64[0]) == kMaxColorPlanes,
                  "one parameter block per SDK colour plane");
    params.planes = warp.fPlanes;
    params.center_h64 = warp.fCenter.h;
    params.center_v64 = warp.fCenter.v;
    params.pixel_aspect_ratio64 = negative.PixelAspectRatio();
    for (uint32_t plane = 0; plane < warp.fPlanes; ++plane) {
        for (int i = 0; i < 4; ++i) {
            params.rad_params64[plane][i] = warp.fRadParams[plane][i];
        }
    }
    return params;
}

}  // namespace

bool extractWarpRectilinearParams(const dng_opcode_WarpRectilinear& opcode,
                                  const dng_negative& negative,
                                  WarpRectilinearParams& params) {
    const dng_warp_params_rectilinear& warp = opcode.WarpParams();
    // The SDK rule (1 plane or the negative's colour channels) is checked here
    // because the fused Stage-3 caller never runs AboutToApply.
    if (!opcode.IsValidForNegative(negative) || warp.fPlanes < 1 ||
        warp.fPlanes > kMaxColorPlanes) {
        return false;
    }

    params = commonWarpParams(warp, negative);
    params.is_rad_nop_all = true;
    params.is_tan_nop_all = true;

    for (uint32_t plane = 0; plane < warp.fPlanes; ++plane) {
        for (int i = 0; i < 2; ++i) {
            params.tan_params64[plane][i] = warp.fTanParams[plane][i];
        }
        params.is_rad_nop_all = params.is_rad_nop_all && warp.IsRadNOP(plane);
        params.is_tan_nop_all = params.is_tan_nop_all && warp.IsTanNOP(plane);
    }
    // A no-op is skipped by the SDK (AboutToApply), never warped.
    return !(params.is_rad_nop_all && params.is_tan_nop_all);
}

WarpRectilinearParams warpFisheyeParams(const dng_opcode_WarpFisheye& opcode, const dng_negative& negative) {
    WarpRectilinearParams params = commonWarpParams(opcode.WarpParams(), negative);
    // dng_warp_params_fisheye: IsRadNOP false, IsTanNOP true for every plane;
    // the tangential words stay 0 and are never read.
    params.is_rad_nop_all = false;
    params.is_tan_nop_all = true;
    params.model = WarpLensModel::kFisheye;
    return params;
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

DngStage3DeviceHandle* dng_stage3_device_dispatch(const halide_buffer_t* mosaic,
                                                  const WarpRectilinearParams* warp,
                                                  const DngCfaInterpolationTable* table,
                                                  int red_x,
                                                  int red_y,
                                                  ceyx::RawPersistentDeviceArena* arena,
                                                  bool stage3_stays_on_device) {
    const halide_device_interface_t* device_interface = dng_halide_gpu_device_interface();
    if (!isDeviceMosaic(mosaic, "dng_stage3_device_dispatch") || device_interface == nullptr) {
        return nullptr;
    }
    if (table == nullptr) {
        std::fprintf(stderr, "[Stage3] dng_stage3_device_dispatch: expected a CFA interpolation table, got null\n");
        return nullptr;
    }
    const bool bayer = dng_cfa_interpolation_table_is_bayer(*table);
    if (warp != nullptr && !bayer) {
        std::fprintf(stderr,
                     "[Stage3] dng_stage3_device_dispatch: the fused demosaic + warp kernel expects a 2x2 "
                     "three-colour Bayer CFA, got a %dx%d CFA with %d colour planes\n",
                     table->pattern_rows, table->pattern_columns, table->planes);
        return nullptr;
    }
    const int width = mosaic->dim[0].extent;
    const int height = mosaic->dim[1].extent;
    // A float32 mosaic (float and 32-bit integer DNGs) runs the _f32 kernels
    // and gives a float32 Stage3; uint16 runs the uint16 kernels.
    const bool float32 = isFloat32(mosaic->type);

    auto handle = std::make_unique<DngStage3DeviceHandle>();
    // Interleaved colour planes of the mosaic's element type with no host allocation. A pipeline output with
    // host == nullptr AND device == 0 is a bounds query, so the device side is
    // bound (lane arena region) or allocated before the kernel runs. The arena
    // region is device-only on a discrete device, so it serves only a Stage3
    // that Stage4 reads on the device; a host Stage3 (harness, host-source
    // Stage4 selector) copies a Halide allocation back instead.
    handle->dst_buf = Buffer<>::make_interleaved(mosaic->type, nullptr, width, height, table->planes);
    // The arena region holds 3 channels (raw_persistent_device_arena.h); a
    // 4-plane Stage3 allocates from Halide.
    if (arena != nullptr && stage3_stays_on_device && table->planes == kStage3ChannelCount) {
        handle->dst_binding.emplace(arena, handle->dst_buf.raw_buffer(),
                                    ceyx::RawDeviceArenaRegion::kStageThreeInterleavedRgbRegion,
                                    handle->dst_buf.size_in_bytes());
        if (!*handle->dst_binding) handle->dst_binding.reset();
    }
    if (!handle->dst_binding && handle->dst_buf.device_malloc(device_interface) != 0) {
        return nullptr;
    }

    const halide_buffer_t* source = mosaic;
    int result = 0;
    if (warp == nullptr && !bayer) {
        // The table as the generator's dense (field, tap, plane, phase) and
        // (plane, phase) inputs; the handle owns both until it is released.
        handle->table = *table;
        std::string pack_error;
        if (!dng_pack_cfa_kernel_taps(handle->table, handle->kernel_taps, &pack_error)) {
            std::fprintf(stderr, "[Stage3] dng_stage3_device_dispatch: %s\n", pack_error.c_str());
            return nullptr;
        }
        const int phases = table->pattern_rows * table->pattern_columns;
        handle->taps_buf = Buffer<int32_t>(handle->kernel_taps.taps.data(), DngCfaKernelTaps::kWordsPerTap,
                                           DngCfaKernelTaps::kKernelSlots, table->planes, phases);
        handle->counts_buf = Buffer<int32_t>(handle->table.counts.data(), table->planes, phases);
        handle->taps_buf.set_host_dirty();
        handle->counts_buf.set_host_dirty();
        // Archive by pattern period: 2x2 and 6x6 patterns have a specialised kernel, every other
        // size the runtime-pattern kernel (same expression, generator param `period`).
        const bool period_two = table->pattern_rows == 2 && table->pattern_columns == 2;
        const bool period_six = table->pattern_rows == 6 && table->pattern_columns == 6;
        const char* kernel_name = float32 ? (period_two ? "dng_cfa_demosaic_period2_f32"
                                             : period_six ? "dng_cfa_demosaic_period6_f32"
                                                          : "dng_cfa_demosaic_f32")
                                          : (period_two ? "dng_cfa_demosaic_period2"
                                             : period_six ? "dng_cfa_demosaic_period6"
                                                          : "dng_cfa_demosaic");
        ceyx::GpuSegmentRequest request =
            ceyx::stage3_segment_request(kernel_name, handle->dst_buf.raw_buffer());
        // Taps reach table->reach pixels; edge taps wrap by the pattern size.
        // ponytail: one repeat for both axes (the larger pattern side) reads a
        // superset of the wrapped rows / columns; per-axis repeat if a
        // non-square pattern's extra halo ever matters.
        request.segmented.push_back(ceyx::stage3_cfa_input(
            source, table->reach, std::max(table->pattern_rows, table->pattern_columns)));
        request.fixed.push_back(handle->taps_buf.raw_buffer());
        request.fixed.push_back(handle->counts_buf.raw_buffer());
        result = ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect&,
                                                      halide_buffer_t* const* crops) {
            halide_buffer_t* const taps = handle->taps_buf.raw_buffer();
            halide_buffer_t* const counts = handle->counts_buf.raw_buffer();
            if (period_two) {
                return callPeriodTwoKernel(float32 ? dng_cfa_demosaic_period2_f32 : dng_cfa_demosaic_period2,
                                           handle->kernel_taps.scalars.data(), crops[1], taps, counts,
                                           table->pattern_columns, table->pattern_rows, width, height,
                                           crops[0], std::make_index_sequence<DngCfaKernelTaps::kPeriodTwoScalars>{});
            }
            const auto kernel = period_six ? (float32 ? dng_cfa_demosaic_period6_f32 : dng_cfa_demosaic_period6)
                                           : (float32 ? dng_cfa_demosaic_f32 : dng_cfa_demosaic);
            return kernel(crops[1], taps, counts, table->pattern_columns, table->pattern_rows, width, height,
                          crops[0]);
        });
    } else if (warp == nullptr) {
        ceyx::GpuSegmentRequest request =
            ceyx::stage3_segment_request(float32 ? "dng_demosaic_bilinear_f32" : "dng_demosaic_bilinear",
                                         handle->dst_buf.raw_buffer());
        // 3x3 bilinear taps, CFA repeat 2.
        request.segmented.push_back(ceyx::stage3_cfa_input(source, 1, 2));
        const auto kernel = float32 ? dng_demosaic_bilinear_f32 : dng_demosaic_bilinear;
        result = ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect&,
                                                      halide_buffer_t* const* crops) {
            return kernel(crops[1], normalizeCfaPhase(red_x), normalizeCfaPhase(red_y), width,
                          height, crops[0]);
        });
    } else {
        // The demosaiced Stage3 the SDK would warp has bounds (0, 0, height, width).
        handle->warp_inputs = buildExactWarpInputs(dng_rect(height, width), *warp);
        if (handle->warp_inputs == nullptr) {
            return nullptr;
        }
        ExactWarpInputs& in = *handle->warp_inputs;
        ceyx::GpuSegmentRequest request =
            ceyx::stage3_segment_request(float32 ? "dng_demosaic_warp_f32" : "dng_demosaic_warp",
                                         handle->dst_buf.raw_buffer());
        request.segmented.push_back(
            {const_cast<halide_buffer_t*>(source), ceyx::GpuBindingRole::kInput,
             [&](const ceyx::GpuRect& tile) {
                 // 3x3 bilinear taps of the frame, CFA repeat 2.
                 return ceyx::gpu_region_expand_cfa(exactWarpDemosaicFrame(exactWarpTapRegion(in, tile)),
                                                    1, 2, width, height);
             }});
        addExactWarpFixedBindings(request, in);
        const uint32_t element_bytes = static_cast<uint32_t>(mosaic->type.bytes());
        request.internal_bytes = [&](const ceyx::GpuRect& tile) {
            return exactWarpDemosaicFrameBytes(exactWarpTapRegion(in, tile), element_bytes);
        };
        const auto kernel = float32 ? dng_demosaic_warp_f32 : dng_demosaic_warp;
        result = ceyx::gpu_run_segmented(request, [&](const ceyx::GpuRect& tile,
                                                      halide_buffer_t* const* crops) {
            const ExactWarpTapRegion tap_region = exactWarpTapRegion(in, tile);
            return kernel(crops[1], in.param_buf.raw_buffer(), in.mode,
                          /*origin_x=*/0, /*origin_y=*/0,
                          in.row_buf.raw_buffer(), in.col_buf.raw_buffer(),
                          in.tile_bounds_buf.raw_buffer(),
                          normalizeCfaPhase(red_x),
                          normalizeCfaPhase(red_y),
                          width, height,
                          tap_region.x_min, tap_region.x_max,
                          tap_region.y_min, tap_region.y_max,
                          crops[0]);
        });
    }
    if (result != 0) {
        return nullptr;
    }
    return handle.release();
}

halide_buffer_t* dng_stage3_device_buffer(DngStage3DeviceHandle* handle) {
    return handle ? handle->dst_buf.raw_buffer() : nullptr;
}

DngStage3DeviceHandle* dng_stage3_device_prepare_warp_render(const halide_buffer_t* mosaic,
                                                             const WarpRectilinearParams& warp) {
    if (!isDeviceMosaic(mosaic, "dng_stage3_device_prepare_warp_render") ||
        dng_halide_gpu_device_interface() == nullptr) {
        return nullptr;
    }
    auto handle = std::make_unique<DngStage3DeviceHandle>();
    // The demosaiced image the SDK would warp has bounds (0, 0, height, width).
    handle->warp_inputs =
        buildExactWarpInputs(dng_rect(mosaic->dim[1].extent, mosaic->dim[0].extent), warp);
    if (handle->warp_inputs == nullptr) {
        return nullptr;
    }
    return handle.release();
}

ExactWarpInputs* dng_stage3_device_warp_inputs(DngStage3DeviceHandle* handle) {
    return handle ? handle->warp_inputs.get() : nullptr;
}

void dng_stage3_device_release(DngStage3DeviceHandle* handle) {
    delete handle;
}
