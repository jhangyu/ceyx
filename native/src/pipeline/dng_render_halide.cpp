#include "dng_render_halide.h"

#include "process_environment.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

// W7b: which Stage4 AOT kernel variant this host bridge talks to. The 3-channel
// split kernel (dng_render_stage4_split) exists to dodge the Halide SPIR-V
// Tuple R==G bug, so every Vulkan AOT target needs it. DNG_STAGE4_SPLIT_KERNEL
// is defined in exactly one place -- cmake/halide_aot.cmake, from
// AOT_TARGET MATCHES "vulkan" -- the same CMake variable that selects the
// linked Stage4 archives (cmake/ffi.cmake). Do not re-derive it here.
// Guards that are about the *kernel variant* (buffer shapes, call sites) key
// off this macro.

#include "HalideBuffer.h"
#include "ceyx_orient.h"
#include "concurrent_dng_host.h"
#include "decode_context.h"
#include "dng_1d_function.h"
#include "dng_1d_table.h"
#include "dng_camera_profile.h"
#include "dng_color_space.h"
#include "dng_color_spec.h"
#include "dng_hue_sat_map.h"
#include "dng_matrix.h"
#include "dng_pixel_buffer.h"
#include "dng_pipeline_config.h"
// R4 item 1: dng_decode_slot_count_relaxed() — reads the configured decode
// slot count for per-decode buffer bookkeeping.
#include "dng_pipeline.h"
#include "dng_render_params.h"
#include "raw_persistent_device_arena.h"
#include "dng_rect.h"
// The fused Bayer demosaic+render AOT entry. Included
// unconditionally -- it is built for every backend (no platform guard), which
// is the whole point of the parity design.
#include "raw_bayer_fused_render.h"
// The fused kernel's own yuv420 output variant.
// Unconditional for the same reason its RGBA8 sibling is -- one archive, every
// backend.
#include "raw_bayer_fused_render_yuv420.h"
// X-Trans fusion (2026-10-02): the fused X-Trans pair, included unconditionally
// for the same reason as the Bayer pair above -- one archive per entry, built
// for every backend.
#include "raw_xtrans_fused_render.h"
#include "raw_xtrans_fused_render_yuv420.h"
#include "raw_linear_rgb_fused_render.h"
#include "raw_linear_rgb_fused_render_yuv420.h"
// The DNG members of the Bayer fused family: demosaic frame + exact warp +
// render (FusedMosaicSource::exact_warp), every backend.
#include "dng_bayer_warp_fused_render.h"
#include "dng_bayer_warp_fused_render_yuv420.h"
// Their float32 twins (pixel=float32): same arguments, float32 mosaic.
#include "dng_bayer_warp_fused_render_f32.h"
#include "dng_bayer_warp_fused_render_yuv420_f32.h"
#include "dng_warp_halide.h"
// Zeroes the yuv420 plane gaps on the device (Stage4Destination).
#include "ceyx_device_zero_fill.h"
// The yuv420 OUTPUT VARIANT of each Stage-4 family. Each sits
// under the SAME conditional as its RGBA8 sibling below, because it is the same
// kernel family with a different destination arity -- selecting between them is
// a FORMAT decision made here on the host, never an Expr inside a kernel.
#if !defined(DNG_STAGE4_SPLIT_KERNEL)
#include "dng_render_stage4.h"
#include "dng_render_stage4_yuv420.h"
#include "dng_render_stage4_f32.h"
#include "dng_render_stage4_yuv420_f32.h"
#endif
// THE sizing arithmetic for CeyxOutputFormat (raw_ffi_api.h's frozen contract).
// Open-coding the yuv420 layout byte count here would be a defect by contract.
#include "ceyx_output_format_size.h"
// THE packed colour table layout, shared with every kernel that reads it.
#include "../../generators/stage4_packed_colour_table_layout.h"
#if defined(DNG_STAGE4_SPLIT_KERNEL)
#include "dng_render_stage4_split.h"
#include "dng_render_stage4_split_yuv420.h"
#include "dng_render_stage4_split_f32.h"
#include "dng_render_stage4_split_yuv420_f32.h"
// The split family's sized-decode pair (see runRenderStage4HalideAotFromDevice).
#include "dng_render_stage4_split_scaled.h"
#include "dng_render_stage4_split_scaled_yuv420.h"
#include "dng_render_stage4_split_scaled_f32.h"
#include "dng_render_stage4_split_scaled_yuv420_f32.h"
#else
// R2 sized decode: pre-average (Variant A) scaled Stage4 kernel of the
// non-split family; the split family's counterpart is included above.
#include "dng_render_stage4_scaled_preavg.h"
// And its yuv420 output variant, linked under the same condition by
// cmake/ffi.cmake. Same geometry, same colour body, different destination.
#include "dng_render_stage4_scaled_preavg_yuv420.h"
#include "dng_render_stage4_scaled_preavg_f32.h"
#include "dng_render_stage4_scaled_preavg_yuv420_f32.h"
#endif
#include "dng_halide_device.h"
#include "dng_opcode_gpu.h"
#include "render_parameter_upload_cache.h"
#include "gpu_capability.h"
#include "gpu_segmented_dispatch.h"
#include "gpu_host_memory.h"
#include "gpu_transfer_counters.h"

// NOTE: the Android/Vulkan Stage4 kernel now writes interleaved
// RGBA8 directly (same dst layout as macOS; construct re-verified 0-error on
// Halide v21 Vulkan by the G2 pre-check Probe A). The planar-output workaround
// (planar D2H + repackPlanarToRGBAMT / repackPlanarToInterleavedMT +
// RepackThreadPool) is retired. Legacy RGB8 callers get a host alpha-strip
// pass (mirrors the macOS strip path); the production fused path writes the
// caller's RGBA buffer with no host repack at all.

namespace {

using Halide::Runtime::Buffer;

// Runtime gate for this file's per-decode diagnostic
// stderr prints (and the chrono::now() calls that exist only to time them).
// Mirrors the pipelineVerbose() lazy-cache pattern in dng_pipeline.cpp
// (same DNG_PIPELINE_VERBOSE env; a separate TU-local static since that
// function lives in dng_pipeline.cpp's own anonymous namespace and isn't
// exported via a header).
bool pipelineVerbose() {
    static const bool cached = []() {
        const std::optional<std::string> v_value = ceyx::process_environment_variable("DNG_PIPELINE_VERBOSE");
        const char *v = v_value ? v_value->c_str() : nullptr;
        return v && v[0] != '0';
    }();
    return cached;
}

#if defined(DNG_STAGE4_SPLIT_KERNEL)
// G2: the split Stage4 generator emits interleaved RGBA8 directly (macOS
// layout; Probe-A verified). The only remaining host pass is the alpha-strip
// RGB8 output no longer exists; the fused production path
// D2Hs straight into the caller's RGBA buffer.

}  // namespace (reopened below)

namespace {

// The alpha-strip helper for legacy RGB8 callers is deleted —
// RGB8 output no longer exists on any platform.

#endif

#if !defined(DNG_STAGE4_SPLIT_KERNEL)
// The per-decode scratch pool this gate targeted only ever existed
// when DNG_STAGE4_SPLIT_KERNEL is defined (the Android/Windows layout) and is
// gone entirely now. On this build there is nothing to bound
// and no gate evidence to produce. SIZE_MAX is the "not compiled here"
// answer, which the concurrent gate prints as an explicit skip: a plain 0
// would be indistinguishable from "the cap held", i.e. a green light for an
// unobservable configuration.
}  // namespace (reopened below)

namespace {

// The per-decode strip scratch for legacy RGB8 callers is
// deleted — RGB8 output no longer exists on any platform.

#endif

// Shared output size computation (MaximumSize / AspectRatio clamp) used by
// the Stage4 entries and the pipeline's output sizing.
dng_point computeOutputSize(const dng_negative& negative,
                            const dng_render& renderer) {
    dng_point dst_size;
    dst_size.h = static_cast<int32>(negative.DefaultFinalWidth());
    dst_size.v = static_cast<int32>(negative.DefaultFinalHeight());
    if (renderer.MaximumSize()) {
        if (Max_uint32(static_cast<uint32>(dst_size.h),
                       static_cast<uint32>(dst_size.v)) >
            renderer.MaximumSize()) {
            const real64 ratio = negative.AspectRatio();
            if (ratio >= 1.0) {
                dst_size.h = static_cast<int32>(renderer.MaximumSize());
                dst_size.v = static_cast<int32>(Max_uint32(1,
                    Round_uint32(static_cast<real64>(dst_size.h) / ratio)));
            } else {
                dst_size.v = static_cast<int32>(renderer.MaximumSize());
                dst_size.h = static_cast<int32>(Max_uint32(1,
                    Round_uint32(static_cast<real64>(dst_size.v) * ratio)));
            }
        }
    }
    return dst_size;
}

// The one scaled test of Stage 4: a source crop rendered to a different
// extent takes a scaled kernel. dng_render_stage4_renders_unscaled answers
// it for the pipeline before Stage 3, the renderer at dispatch.
bool stage4ExtentIsScaled(int source_width, int source_height,
                          int destination_width, int destination_height) {
    return source_width != destination_width || source_height != destination_height;
}


// struct RenderParams moved to include/dng_render_params.h (extract-only: no
// member added, removed, reordered or re-defaulted).

void copyRenderSettings(const dng_render& src, dng_render& dst) {
    dst.SetWhiteXY(src.WhiteXY());
    dst.SetExposure(src.Exposure());
    dst.SetShadows(src.Shadows());
    dst.SetToneCurve(src.ToneCurve());
    dst.SetFinalSpace(src.FinalSpace());
    dst.SetFinalPixelType(src.FinalPixelType());
    dst.SetMaximumSize(src.MaximumSize());
}

// Mutex rework: acquire() returns a raw
// dng_host* that concurrent decodes share. AUDITED SAFE, cache retained
// deliberately — recorded here so the next reader does not re-open a settled
// question:
//   - ConcurrentDngHost has four members (concurrent_dng_host.h:302-305).
//     requestedThreads_ and cachedConfig_ (:303-304) are written in the
//     constructor (:39-40) and read-only thereafter (:46-49). decodeContext_
//     (:305) is per-decode state, but this cached host is only used by the
//     quality-lock render path, which never calls setDecodeContext(); it stays
//     null here. inFlightOverride_ (:302) is a TEST SEAM with a public mutator
//     (:96) — a write to it on a shared host WOULD be unsynchronised against
//     every area task that reads it via inFlightCount() (:296-299), so the
//     safety of this cache depends on production never calling that setter.
//     Only native/tests/test_concurrent_decode.cpp does, and only on hosts it
//     constructs itself. If that ever stops being true, this cache stops being
//     safe — do not add a second caller of setInFlightOverrideForTest without
//     revisiting this paragraph.
//   - PerformAreaTask keeps every piece of mutable state on the stack —
//     futures, exceptionMutex, caughtException, lastWorkDoneUs
//     (concurrent_dng_host.h:164-166, :185).
//   - The dng_host base's Allocator()/Sniffer() are SDK defaults, already
//     shared across today's fresh-per-decode hosts, so sharing adds nothing
//     new.
// The residual concern from this object is thread amplification, not
// correctness, and that is handled by the fan-out divisor in
// PerformAreaTaskThreads() (concurrent_dng_host.h:62-89). Do not "fix" this by
// constructing a host per call without re-reading that analysis.
class CachedRenderHost {
public:
    dng_host* acquire(uint32_t requested_threads) {
        if (requested_threads == 0) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!host_ || threads_ != requested_threads) {
            host_ = std::make_unique<ConcurrentDngHost>(requested_threads);
            threads_ = requested_threads;
        }
        return host_.get();
    }

private:
    std::mutex mutex_;
    std::unique_ptr<ConcurrentDngHost> host_;
    uint32_t threads_ = 0;
};

CachedRenderHost& qualityLockRenderHostCache() {
    static CachedRenderHost cache;
    return cache;
}

void extractStage3Interleaved(dng_image* image,
                              const dng_rect& area,
                              std::vector<float>& out,
                              uint32_t& w,
                              uint32_t& h,
                              uint32_t& p) {
    w = area.W();
    h = area.H();
    p = image->Planes();
    out.resize(static_cast<size_t>(w) * h * p);

    dng_pixel_buffer buffer;
    buffer.fArea = area;
    buffer.fPlane = 0;
    buffer.fPlanes = p;
    buffer.fPixelType = ttFloat;
    buffer.fPixelSize = sizeof(float);
    buffer.fData = out.data();
    buffer.fRowStep = static_cast<int32>(w * p);
    buffer.fColStep = static_cast<int32>(p);
    buffer.fPlaneStep = 1;
    image->Get(buffer);
}

bool borrowImageInterleaved8(dng_image* image,
                             const dng_rect& area,
                             std::unique_ptr<dng_const_tile_buffer>& borrowedTile,
                             const uint8_t*& borrowedPtr,
                             uint32_t& w,
                             uint32_t& h,
                             uint32_t& p,
                             int32_t& rowStep,
                             int32_t& colStep,
                             int32_t& planeStep) {
    borrowedTile.reset();
    borrowedPtr = nullptr;
    rowStep = 0;
    colStep = 0;
    planeStep = 0;

    if (!image || area.IsEmpty() || image->PixelType() != ttByte) {
        return false;
    }

    w = area.W();
    h = area.H();
    p = image->Planes();
    auto tile = std::make_unique<dng_const_tile_buffer>(*image, area);
    if (tile->fPixelType != ttByte || tile->fPlanes != static_cast<int32>(p)) {
        return false;
    }

    borrowedPtr = tile->ConstPixel_uint8(area.t, area.l, 0);
    if (!borrowedPtr) {
        return false;
    }

    rowStep = tile->fRowStep;
    colStep = tile->fColStep;
    planeStep = tile->fPlaneStep;
    borrowedTile = std::move(tile);
    return true;
}

void packBorrowedInterleaved8(const uint8_t* srcBase,
                              uint32_t w,
                              uint32_t h,
                              uint32_t p,
                              int32_t rowStep,
                              int32_t colStep,
                              int32_t planeStep,
                              std::vector<uint8_t>& out) {
    out.resize(static_cast<size_t>(w) * h * p);
    if (!srcBase) {
        return;
    }

    const size_t rowElements = static_cast<size_t>(w) * p;
    if (colStep == static_cast<int32_t>(p) && planeStep == 1) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* srcRow = srcBase + static_cast<int64_t>(y) * rowStep;
            uint8_t* dstRow = out.data() + static_cast<size_t>(y) * rowElements;
            std::memcpy(dstRow, srcRow, rowElements * sizeof(uint8_t));
        }
        return;
    }

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t dstBase = (static_cast<size_t>(y) * w + x) * p;
            const int64_t srcBaseIdx = static_cast<int64_t>(y) * rowStep +
                                       static_cast<int64_t>(x) * colStep;
            for (uint32_t c = 0; c < p; ++c) {
                out[dstBase + c] = srcBase[srcBaseIdx + static_cast<int64_t>(c) * planeStep];
            }
        }
    }
}

void matrixToRowMajor3x3(const dng_matrix& m, float out9[9]) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out9[r * 3 + c] = static_cast<float>(m[r][c]);
        }
    }
}

void toIdentityHueSat(std::vector<float>& table) {
    // Halide Buffer(width=count, height=3) expects planar-by-component:
    // table(entry, comp) == data[entry + comp * count].
    // Use the minimum safe 2x2x2 map shape. Android Vulkan Stage4 avoids
    // runtime 2D/3D selection and always samples the 3D path.
    table = {
        0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
    };
}

}  // namespace
// Extract-only: moved out of the anonymous namespace so the LibRaw builder
// can make "identity" explicit. Body unchanged.

void toIdentityHueSatMap(std::vector<float>& table,
                         int32_t& hue_div,
                         int32_t& sat_div,
                         int32_t& val_div,
                         int32_t& has_table) {
    toIdentityHueSat(table);
    hue_div = 2;
    sat_div = 2;
    val_div = 2;
    has_table = 0;
}

namespace {  // reopen the file-local namespace.

bool isSafeHueSatMap(const std::vector<float>& table,
                     int32_t hue_div,
                     int32_t sat_div,
                     int32_t val_div,
                     int32_t has_table) {
    if (table.size() < 3 || (table.size() % 3) != 0) {
        return false;
    }
    if (has_table == 0) {
        return true;
    }

    if (hue_div <= 0 || sat_div <= 0 || val_div <= 0) {
        return false;
    }

    const size_t entry_count = table.size() / 3;
    const size_t min_entries =
        static_cast<size_t>(hue_div) *
        static_cast<size_t>(sat_div) *
        static_cast<size_t>(val_div);
    return entry_count >= min_entries;
}

void ensureSafeHueSatMap(std::vector<float>& table,
                         int32_t& hue_div,
                         int32_t& sat_div,
                         int32_t& val_div,
                         int32_t& has_table) {
    if (!isSafeHueSatMap(table, hue_div, sat_div, val_div, has_table)) {
        toIdentityHueSatMap(table, hue_div, sat_div, val_div, has_table);
    }
}

}  // namespace
// Extract-only: moved out of the anonymous namespace. Body unchanged.

void toIdentityCurve(std::vector<float>& table) {
    table.resize(dng_1d_table::kTableSize + 2);
    for (int i = 0; i <= dng_1d_table::kTableSize; ++i) {
        table[static_cast<size_t>(i)] =
            static_cast<float>(i) / static_cast<float>(dng_1d_table::kTableSize);
    }
    table[static_cast<size_t>(dng_1d_table::kTableSize + 1)] = 1.0f;
}

namespace {  // reopen the file-local namespace.

void copyHueSatMap(const dng_hue_sat_map& map,
                   std::vector<float>& out,
                   int32_t& hue_div,
                   int32_t& sat_div,
                   int32_t& val_div) {
    uint32_t h = 0, s = 0, v = 0;
    map.GetDivisions(h, s, v);
    hue_div = static_cast<int32_t>(h);
    sat_div = static_cast<int32_t>(s);
    val_div = static_cast<int32_t>(v);

    const uint32_t count = map.DeltasCount();
    out.resize(static_cast<size_t>(count) * 3u);
    if (count == 0) {
        return;
    }

    const auto* deltas = map.GetConstDeltas();
    // Convert SDK interleaved HSBModify array into planar layout expected by
    // Halide Buffer(count, 3): [all hue][all sat][all val].
    const size_t n = static_cast<size_t>(count);
    for (size_t i = 0; i < n; ++i) {
        out[i] = deltas[i].fHueShift;
        out[n + i] = deltas[i].fSatScale;
        out[2 * n + i] = deltas[i].fValScale;
    }
}

// THE nine colour tables, packed (stage4_packed_colour_table_layout.h) and
// bound as float pairs to every kernel family on every target. The runner
// binds them; dng_render_params_device_buffer_sizes sizes them.
constexpr size_t kPackedRenderTableCount = 9;
std::array<std::vector<float>, kPackedRenderTableCount> packRenderTables(const RenderParams& params) {
    namespace colour_layout = ceyx::stage4_colour_table_layout;
    return {colour_layout::pack_curve(params.exp_ramp),
            colour_layout::pack_curve(params.tone_curve),
            colour_layout::pack_curve(params.encode_gamma),
            colour_layout::pack_hue_saturation_map(params.huesat_table),
            colour_layout::pack_curve(params.huesat_encode),
            colour_layout::pack_curve(params.huesat_decode),
            colour_layout::pack_hue_saturation_map(params.look_table),
            colour_layout::pack_curve(params.look_encode),
            colour_layout::pack_curve(params.look_decode)};
}

}  // namespace
// buildRenderParams and runRenderStage4HalideAotFromDevice sit outside the
// anonymous namespace so the LibRaw frontend can reach THE shared Stage4 core.

bool buildRenderParams(dng_host& host,
                       dng_negative& negative,
                       const dng_render& renderer,
                       const PipelineConfig& config,
                       RenderParams& params) {
    dng_camera_profile_id profileID;
    AutoPtr<dng_color_spec> spec(negative.MakeColorSpec(profileID));
    if (!spec.Get()) {
        return false;
    }

    if (renderer.WhiteXY().IsValid()) {
        spec->SetWhiteXY(renderer.WhiteXY());
    } else if (negative.HasCameraNeutral()) {
        spec->SetWhiteXY(spec->NeutralToXY(negative.CameraNeutral()));
    } else if (negative.HasCameraWhiteXY()) {
        spec->SetWhiteXY(negative.CameraWhiteXY());
    } else {
        spec->SetWhiteXY(D55_xy_coord());
    }

    const dng_matrix camera_to_rgb =
        dng_space_ProPhoto::Get().MatrixFromPCS() * spec->CameraToPCS();
    const dng_matrix rgb_to_final =
        renderer.FinalSpace().MatrixFromPCS() * dng_space_ProPhoto::Get().MatrixToPCS();
    params.camera_to_rgb_mat = camera_to_rgb;
    params.rgb_to_final_mat = rgb_to_final;
    params.camera_white_vec = spec->CameraWhite();

    matrixToRowMajor3x3(camera_to_rgb, params.camera_to_rgb);
    matrixToRowMajor3x3(rgb_to_final, params.rgb_to_final);
    const dng_vector& cw = spec->CameraWhite();
    if (cw.Count() >= 3) {
        params.camera_white[0] = static_cast<float>(cw[0]);
        params.camera_white[1] = static_cast<float>(cw[1]);
        params.camera_white[2] = static_cast<float>(cw[2]);
    }

    const real64 exposure =
        renderer.Exposure() +
        negative.TotalBaselineExposure(profileID) -
        (std::log(negative.Stage3Gain()) / std::log(2.0));

    const real64 white = 1.0 / std::pow(2.0, std::max<real64>(0.0, exposure));
    real64 black =
        renderer.Shadows() * negative.ShadowScale() * negative.Stage3Gain() * 0.001;
    black = std::min<real64>(black, 0.99 * white);

    dng_function_exposure_ramp ramp_fn(white, black, black);
    dng_1d_table exp_table;
    exp_table.Initialize(host.Allocator(), ramp_fn);
    params.exp_table_ref.Initialize(host.Allocator(), ramp_fn);

    dng_function_exposure_tone exposure_tone(exposure);
    dng_1d_concatenate total_tone(exposure_tone, renderer.ToneCurve());
    dng_1d_table tone_table;
    tone_table.Initialize(host.Allocator(), total_tone);
    params.tone_table_ref.Initialize(host.Allocator(), total_tone);

    dng_1d_table gamma_table;
    gamma_table.Initialize(host.Allocator(), renderer.FinalSpace().GammaFunction());
    params.gamma_table_ref.Initialize(host.Allocator(), renderer.FinalSpace().GammaFunction());

    params.exp_ramp.assign(exp_table.Table(), exp_table.Table() + dng_1d_table::kTableSize + 2);
    params.tone_curve.assign(tone_table.Table(), tone_table.Table() + dng_1d_table::kTableSize + 2);
    params.encode_gamma.assign(gamma_table.Table(), gamma_table.Table() + dng_1d_table::kTableSize + 2);

    toIdentityHueSatMap(params.huesat_table,
                        params.huesat_hue_div,
                        params.huesat_sat_div,
                        params.huesat_val_div,
                        params.huesat_has_table);
    toIdentityHueSatMap(params.look_table,
                        params.look_hue_div,
                        params.look_sat_div,
                        params.look_val_div,
                        params.look_has_table);
    toIdentityCurve(params.huesat_encode);
    toIdentityCurve(params.huesat_decode);
    toIdentityCurve(params.look_encode);
    toIdentityCurve(params.look_decode);

    const dng_camera_profile* profile = negative.ProfileByID(profileID);
    if (profile) {
        AutoPtr<dng_hue_sat_map> hs_map(profile->HueSatMapForWhite(spec->WhiteXY()));
        if (hs_map.Get() && hs_map->IsValid()) {
            params.huesat_map_ref.Reset(new dng_hue_sat_map(*hs_map.Get()));
            copyHueSatMap(*hs_map.Get(),
                          params.huesat_table,
                          params.huesat_hue_div,
                          params.huesat_sat_div,
                          params.huesat_val_div);
            params.huesat_has_table = 1;
        }

        if (profile->HasLookTable() && profile->LookTable().IsValid()) {
            params.look_map_ref.Reset(new dng_hue_sat_map(profile->LookTable()));
            copyHueSatMap(profile->LookTable(),
                          params.look_table,
                          params.look_hue_div,
                          params.look_sat_div,
                          params.look_val_div);
            params.look_has_table = 1;
        }

        if (profile->HueSatMapEncoding() != encoding_Linear) {
            AutoPtr<dng_1d_table> encode_table;
            AutoPtr<dng_1d_table> decode_table;
            BuildHueSatMapEncodingTable(host.Allocator(),
                                        profile->HueSatMapEncoding(),
                                        encode_table,
                                        decode_table,
                                        false);
            if (encode_table.Get() && decode_table.Get()) {
                params.huesat_encode.assign(encode_table->Table(),
                                            encode_table->Table() + dng_1d_table::kTableSize + 2);
                params.huesat_decode.assign(decode_table->Table(),
                                            decode_table->Table() + dng_1d_table::kTableSize + 2);
                params.huesat_encode_ref.Reset(encode_table.Release());
                params.huesat_decode_ref.Reset(decode_table.Release());
                params.huesat_has_encoding = 1;
            }
        }

        if (profile->LookTableEncoding() != encoding_Linear) {
            AutoPtr<dng_1d_table> encode_table;
            AutoPtr<dng_1d_table> decode_table;
            BuildHueSatMapEncodingTable(host.Allocator(),
                                        profile->LookTableEncoding(),
                                        encode_table,
                                        decode_table,
                                        false);
            if (encode_table.Get() && decode_table.Get()) {
                params.look_encode.assign(encode_table->Table(),
                                          encode_table->Table() + dng_1d_table::kTableSize + 2);
                params.look_decode.assign(decode_table->Table(),
                                          decode_table->Table() + dng_1d_table::kTableSize + 2);
                params.look_encode_ref.Reset(encode_table.Release());
                params.look_decode_ref.Reset(decode_table.Release());
                params.look_has_encoding = 1;
            }
        }
    }

    // Every Stage-4 kernel reads the hue/sat maps in the one packed layout
    // (stage4_packed_colour_table_layout.h) and handles a 2-D map (val_div 1)
    // itself, exactly as the SDK does: no value interpolation, so the map node
    // is used as is. Only the shape is sanitized here; the map is never
    // promoted to 3-D, because interpolating two copies of a layer,
    // (1 - v) * A + v * A, is not A in float and moved Stage 4 bytes.
    ensureSafeHueSatMap(params.huesat_table,
                        params.huesat_hue_div,
                        params.huesat_sat_div,
                        params.huesat_val_div,
                        params.huesat_has_table);
    ensureSafeHueSatMap(params.look_table,
                        params.look_hue_div,
                        params.look_sat_div,
                        params.look_val_div,
                        params.look_has_table);

    return true;
}

bool dng_render_params_device_buffer_sizes(dng_host& host,
                                           dng_negative& negative,
                                           const dng_render& renderer,
                                           std::vector<uint64_t>& sizes) {
    RenderParams params;
    // buildRenderParams never reads its PipelineConfig; a default one is exact.
    if (!buildRenderParams(host, negative, renderer, PipelineConfig{}, params)) {
        fprintf(stderr, "[Stage4] render parameter sizes: the negative has no colour spec\n");
        return false;
    }
    for (const std::vector<float>& table : packRenderTables(params)) {
        sizes.push_back(table.size() * sizeof(float));
    }
    sizes.push_back(sizeof(params.camera_white));
    sizes.push_back(sizeof(params.camera_to_rgb));
    sizes.push_back(sizeof(params.rgb_to_final));
    return true;
}

// Stage4 failure-reason channel. Thread-local so overlapping decodes (which
// take a shared_lock and run concurrently) cannot clobber each
// other's reason. Both runners reset this to kNone on entry; see the staleness
// contract on the declaration in dng_render_params.h.
static thread_local Stage4FailureReason g_stage4_failure_reason =
    Stage4FailureReason::kNone;

void dngRenderStage4ResetFailureReason() {
    g_stage4_failure_reason = Stage4FailureReason::kNone;
}

Stage4FailureReason dngRenderStage4LastFailureReason() {
    return g_stage4_failure_reason;
}

// Lead-assigned scope addition (2026-09-11, C4 device->host copy bracket):
// thread_local so overlapping decodes on different lanes cannot clobber each
// other's reading, same discipline as g_stage4_failure_reason above. Reset to
// 0.0 at entry of every runRenderStage4HalideAotFromDevice call; set to the
// measured elapsed ms only when a delivery copy actually runs.
static thread_local double g_last_device_to_host_copy_ms = 0.0;

// There is no dng_now_ms() in this tree (raw_gpu_pipeline.cpp and
// libraw_gpu_input_adapter.cpp each spell their own local nowMs() for the
// same reason); this TU needs its own for the same monotonic-ms style.
double nowMsForDeviceToHostCopyBracket() {
    using Clock = std::chrono::high_resolution_clock;
    return std::chrono::duration<double, std::milli>(
               Clock::now().time_since_epoch())
        .count();
}

double runRenderStage4LastDeviceToHostCopyMilliseconds() {
    return g_last_device_to_host_copy_ms;
}

// Per-decode "the kernel wrote the caller's own pages" signal (a pool slot on
// a unified device), thread_local for the same reason as the device-to-host
// copy bracket above: an overlapping decode on another lane must not clobber
// this lane's reading.
static thread_local bool g_last_caller_destination_wrap_was_used = false;

bool runRenderStage4LastCallerDestinationWrapWasUsed() {
    return g_last_caller_destination_wrap_was_used;
}

// RGBA8 destination-scratch accounting.
//
// WHAT IS COUNTED, stated precisely because a vaguely-defined counter is worse
// than none: the RGBA8-shaped DESTINATION bytes this decode caused to exist IN
// ADDITION TO the caller's own delivered buffer. Concretely, the device-side
// destination allocation Stage-4 needs when it is not writing the caller's own
// pages -- the arena's kDestinationRgba8Region, or Halide's own device malloc
// for the destination buffer.
//
// It is therefore ZERO in exactly three situations, and all three are honest:
//   * the kernel wrote the caller's own pool slot (nothing extra
//     materialised);
//   * no device destination is involved at all;
//   * the output format is yuv420, whose destination is three planes totalling
//     1.5 B/px -- there is no RGBA8 scratch anywhere on that path.
// The third is the scratch-accounting claim. It is only readable AS a claim because the first
// two make the counter capable of reporting nonzero: the rgba8 arena/device
// path moves it to a full w*h*4, which is the positive control that keeps a
// yuv420 zero from being indistinguishable from an unwired counter.
//
// TWO READINGS, deliberately, because they answer different questions:
//   * the per-decode value is thread_local and reset at entry, same discipline
//     as the C4 bracket above -- it says what THIS decode did, so a preceding
//     rgba8 decode on the same process cannot poison a yuv420 assertion;
//   * the high-water is process-wide and monotonic -- it says what the worst
//     decode ever did, which is what a "no full frame ever materialises"
//     assertion over a whole run needs.
static thread_local uint64_t g_last_rgba_scratch_bytes = 0;
static std::atomic<uint64_t> g_rgba_scratch_high_water_bytes{0};

void noteStage4RgbaScratchBytes(uint64_t bytes) {
    g_last_rgba_scratch_bytes = bytes;
    uint64_t previous =
        g_rgba_scratch_high_water_bytes.load(std::memory_order_relaxed);
    while (bytes > previous &&
           !g_rgba_scratch_high_water_bytes.compare_exchange_weak(
               previous, bytes, std::memory_order_relaxed)) {
    }
}

uint64_t runRenderStage4LastRgbaScratchBytes() {
    return g_last_rgba_scratch_bytes;
}

uint64_t runRenderStage4RgbaScratchHighWaterBytes() {
    return g_rgba_scratch_high_water_bytes.load(std::memory_order_relaxed);
}

// TEST-ONLY fault injection. The hazard is the
// kernel-failure return that happens AFTER halide_metal_run has already
// committed a command buffer writing the caller's pages; a real nonzero AOT
// result almost always means the failure surfaced BEFORE commit, which is why
// the hazard is not reachable by ordinary means and why a check for it could
// never be seen red without this hook. Arming it makes
// runRenderStage4HalideAotFromDevice treat an otherwise SUCCESSFUL kernel
// dispatch as failed, at exactly the post-submission position that hazard describes.
//
// Process-wide (not thread_local) on purpose: the gate arms it once on the
// main thread and then drives concurrent lanes, which is the only load under
// which an unretired command buffer is observable at all.
//
// Disarmed (0) in every production configuration; nothing in the shipping
// code path ever calls the setter.
//
// Shipping decision: the setter/getter pair
// below IS exported from the production dylib (nm confirms
// `T _dngRenderStage4SetKernelFailureInjectionArmed`). It is not guarded
// behind a test-build macro on purpose -- test_concurrent_raw_decode_wrapped
// (native/tests/test_concurrent_raw_decode_wrapped.cpp) links this symbol
// dynamically against the shipping dylib to drive the red/green fault-
// injection evidence chain, and a test-build guard would remove the symbol
// from exactly the binary that evidence chain depends on. Default-armed
// state is 0 and no production caller exists (verified: grep over native/,
// plugin/, app/ finds no caller besides the test above and the header
// declaration). Accepted risk: an exported switch that can make every
// wrapped decode fail if some future caller mis-arms it in production.
static std::atomic<int> g_stage4_kernel_failure_injection_is_armed{0};

extern "C" void dngRenderStage4SetKernelFailureInjectionArmed(int armed) {
    g_stage4_kernel_failure_injection_is_armed.store(armed != 0,
                                                     std::memory_order_seq_cst);
}

extern "C" int dngRenderStage4KernelFailureInjectionIsArmed() {
    return g_stage4_kernel_failure_injection_is_armed.load(
               std::memory_order_seq_cst)
               ? 1
               : 0;
}

// Where Stage4 writes its frame, in either output format. Decided once per
// decode, the same way on every backend, from the capability record and from
// whether the caller's memory is a GPU-visible pool slot (gpu_host_memory.h):
//   unified device:  the kernel writes the slot itself (0 copies);
//   discrete device: the kernel writes the lane's destination region in
//                    device memory, then one device copy moves the frame into
//                    the slot (1 DMA).
// Caller memory that is not a pool slot is served through a temporary pool
// allocation for this decode plus one memcpy into the caller's memory.
// ponytail: per-decode allocation for non-slot callers (tests, harnesses);
// production callers pass pool slots. Upgrade: those callers allocate slots.
//
// rgba8 binds the frame as one interleaved buffer. yuv420 binds the whole
// destination as one byte block and gives the kernel three plane views
// cropped from it at the layout's plane offsets (ceyx::yuv420_plane_layout);
// the offsets are 256-byte aligned, which every backend accepts as a buffer
// binding offset, so the planes are written in place. The device block has
// the same layout, so the discrete copy is one copy of the whole block.
//
// Pool slots are GPU-write-only: every byte of the frame, the yuv420 gaps
// included, is written by GPU work, and no CPU code writes a slot (the
// converter refuses one, ceyx_yuv420_to_rgba8). So the CPU cache never holds a
// dirty line over a slot, and the only host-cache handoff is the invalidate
// after the GPU work retires (vkInvalidateMappedMemoryRanges: contents are
// undefined only for host-WRITTEN ranges invalidated without a flush).
//
// GPU work against a slot retires before the slot is released: after a
// kernel failure the Metal command buffer may already be committed and still
// writing the slot, and the caller may reuse the slot as soon as the decode
// returns. So the destructor waits whenever the success path did not.
//
// Teardown order: plane crops, then the slot binding, then the arena binding
// (a crop refers to its block's device handle). The two Buffer members are
// declared before the arena binding, so the binding detaches first; the slot
// binding is dropped in the destructor body, before any Buffer destructs (a
// Buffer must never see a device handle it does not own).
//
// A device-frame consumer (the display surface) replaces the caller memory:
// the kernel writes the device output (the lane's destination region, or a
// Halide allocation) in the consumer's pixel order on every device, and the
// consumer's one GPU copy takes it. No host memory is involved.
class Stage4Destination {
 public:
    Stage4Destination(uint8_t* caller, int32_t output_format, int width, int height,
                      ceyx::RawPersistentDeviceArena* arena,
                      const Stage4DeviceFrameConsumer* consumer)
        : caller_(caller), yuv420_(output_format == 1), consumer_(consumer) {
        const int64_t byte_count = ceyx::output_format_byte_count(output_format, width, height);
        if (byte_count <= 0) return;
        byte_count_ = static_cast<size_t>(byte_count);
        if (consumer_ != nullptr) {
            if (yuv420_ || caller != nullptr || consumer_->take_frame == nullptr ||
                consumer_->width != width || consumer_->height != height) {
                fprintf(stderr,
                        "[Stage4] device-frame consumer refused: wants %dx%d rgba8 with no "
                        "caller memory, decode is %dx%d format %d\n",
                        consumer_->width, consumer_->height, width, height, output_format);
                return;
            }
            output_blue_first_ = consumer_->output_blue_first != 0 ? 1 : 0;
            ready_ = bind_device_output(arena, width, height);
            return;
        }
        ceyx::GpuHostAllocation found{};
        size_t offset = 1;
        uint8_t* slot = caller;
        if (!ceyx::gpu_host_memory_find(caller, byte_count_, &found, &offset) || offset != 0) {
            if (!ceyx::gpu_host_memory_allocate(byte_count_, &temporary_) ||
                temporary_.device_buffer == 0) {
                return;
            }
            slot = static_cast<uint8_t*>(temporary_.host);
        }
        slot_view_ = frame_view(slot, width, height);
        if (ceyx::gpu_host_memory_bind_halide_buffer(slot_view_.raw_buffer(), slot) != 0) {
            return;
        }
        slot_is_bound_ = true;
        // No flush before the GPU writes: pool slots are GPU-write-only (the
        // CPU never writes one), so the CPU cache holds no dirty line over
        // the slot that a later write-back could lay over the GPU's output.
        if (!ceyx::gpu_capability_record().unified_memory &&
            !bind_device_output(arena, width, height)) {
            return;
        }
        if (!yuv420_) {
            // rgba8 writes over the bytes a yuv420 layout keeps as gaps.
            if (temporary_.host == nullptr) ceyx::gpu_host_memory_set_zero_gap_layout(slot, 0);
            ready_ = true;
            return;
        }
        ready_ = crop_planes(width, height) && zero_plane_gaps(slot, width, height);
    }

    ~Stage4Destination() {
        // The decode already failed (only the success path retires the work),
        // so the caller gets that error; a failure here is reported loudly.
        if (slot_is_bound_ && !gpu_work_retired_) {
            report_cleanup_rc("slot wait", halide_device_sync(nullptr, slot_view_.raw_buffer()));
        }
        if (consumer_ != nullptr && uses_device_output_ && !gpu_work_retired_) {
            report_cleanup_rc("device output wait",
                              halide_device_sync(nullptr, device_output_.raw_buffer()));
        }
        for (Buffer<uint8_t>& plane : planes_) {
            report_cleanup_rc("plane crop release",
                              halide_device_release_crop(nullptr, plane.raw_buffer()));
        }
        if (slot_is_bound_) {
            ceyx::gpu_host_memory_unbind_halide_buffer(slot_view_.raw_buffer());
        }
        device_output_binding_.reset();
        if (temporary_.host != nullptr) {
            slot_view_ = Buffer<uint8_t>();
            ceyx::gpu_host_memory_free(temporary_.host);
        }
    }

    Stage4Destination(const Stage4Destination&) = delete;
    Stage4Destination& operator=(const Stage4Destination&) = delete;

    bool ready() const { return ready_; }

    // rgba8: the buffer the kernel writes, the slot itself or the device output.
    halide_buffer_t* kernel_output() { return block(); }

    // yuv420: the kernel's plane views (0 = Y, 1 = Cb, 2 = Cr).
    Buffer<uint8_t>& plane(int index) { return planes_[index]; }

    // RGBA8 device bytes this decode holds in addition to the caller's
    // buffer; yuv420 has no RGBA8 scratch.
    uint64_t rgba_scratch_bytes() const {
        const bool extra = uses_device_output_ || temporary_.host != nullptr;
        return extra && !yuv420_ ? byte_count_ : 0u;
    }

    // True when the kernel wrote the caller's own pages.
    bool kernel_writes_caller_pages() const {
        return consumer_ == nullptr && !uses_device_output_ && temporary_.host == nullptr;
    }

    // True when delivery copies the frame towards host-visible caller memory
    // (the copy the device-to-host bracket times).
    bool delivery_copies_to_caller() const {
        return consumer_ == nullptr && !kernel_writes_caller_pages();
    }

    // The rgba8 kernels' pixel-order input (stage4_rgba8_channel).
    int32_t output_blue_first() const { return output_blue_first_; }

    // After a successful kernel: the copy into the slot (discrete), the wait
    // for the GPU, and the memcpy into non-slot caller memory; or the
    // consumer's GPU copy. 0 on success.
    int deliver() {
        if (consumer_ != nullptr) {
            const int32_t take_rc =
                consumer_->take_frame(consumer_->context, device_output_.raw_buffer());
            if (take_rc != 0) return take_rc;
            gpu_work_retired_ = true;
            return 0;
        }
        if (uses_device_output_) {
            const int copy_rc = ceyx::raw_device_arena_copy(device_output_.raw_buffer(),
                                                             slot_view_.raw_buffer());
            if (copy_rc != 0) return copy_rc;
        }
        const int sync_rc = halide_device_sync(nullptr, slot_view_.raw_buffer());
        if (sync_rc != 0) return sync_rc;
        gpu_work_retired_ = true;
        // Host and device are the same bytes: nothing owes a copy-back, only
        // the CPU cache drops its stale lines.
        const int invalidate_rc =
            ceyx::gpu_host_memory_invalidate_host_cache(slot_view_.raw_buffer()->host, byte_count_);
        if (invalidate_rc != 0) return invalidate_rc;
        slot_view_.raw_buffer()->set_device_dirty(false);
        for (Buffer<uint8_t>& plane : planes_) {
            plane.raw_buffer()->set_device_dirty(false);
        }
        if (temporary_.host != nullptr) {
            std::memcpy(caller_, temporary_.host, byte_count_);
            ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kCpuCopy, byte_count_);
        }
        return 0;
    }

 private:
    // The whole frame over `host` (nullptr for the device output): interleaved
    // RGBA8, or the yuv420 destination as one byte row.
    Buffer<uint8_t> frame_view(uint8_t* host, int width, int height) const {
        return yuv420_ ? Buffer<uint8_t>(host, static_cast<int>(byte_count_), 1)
                       : Buffer<uint8_t>::make_interleaved(host, width, height, 4);
    }

    halide_buffer_t* block() {
        return uses_device_output_ ? device_output_.raw_buffer() : slot_view_.raw_buffer();
    }

    // The frame in device memory: the lane's destination region, or (no lane
    // arena) a Halide allocation for this decode.
    bool bind_device_output(ceyx::RawPersistentDeviceArena* arena, int width, int height) {
        uses_device_output_ = true;
        device_output_ = frame_view(nullptr, width, height);
        device_output_binding_.emplace(arena, device_output_.raw_buffer(),
                                       ceyx::RawDeviceArenaRegion::kDestinationRgba8Region,
                                       byte_count_);
        return *device_output_binding_ ||
               device_output_.device_malloc(dng_halide_gpu_device_interface()) == 0;
    }

    // Three plane views sharing the block's device memory at the layout's
    // byte offsets. halide_device_crop derives the byte offset from the
    // dimension minima ((plane min - block min) * block stride, summed over
    // the block's dimensions), so the plane is presented as starting offset
    // bytes into the block's single row, then its minimum goes back to 0,
    // the origin the kernels index from.
    bool crop_planes(int width, int height) {
        layout_ = ceyx::yuv420_plane_layout(width, height);
        halide_buffer_t* frame = block();
        for (int index = 0; index < 3; ++index) {
            uint8_t* host = frame->host != nullptr ? frame->host + layout_.offset[index] : nullptr;
            planes_[index] = Buffer<uint8_t>(host, layout_.width[index], layout_.height[index]);
            halide_buffer_t* plane_buffer = planes_[index].raw_buffer();
            plane_buffer->dim[0].min = static_cast<int32_t>(layout_.offset[index]);
            const int crop_rc = halide_device_crop(nullptr, frame, plane_buffer);
            plane_buffer->dim[0].min = 0;
            if (crop_rc != 0 || plane_buffer->device == 0) return false;
        }
        return true;
    }

    static void report_cleanup_rc(const char* step, int rc) {
        if (rc != 0) fprintf(stderr, "[Stage4] destination cleanup: %s failed rc=%d (expected 0)\n", step, rc);
    }

    // The kernels never write the alignment gaps after each plane, and the
    // contract says they read as zero (raw_ffi_api.h). The GPU writes them:
    // one zero-fill kernel per gap over a crop of the block (the slot, or the
    // device output whose copy carries them into the slot), before the
    // kernels run. A kernel write moves no bytes between host and device; a
    // CPU write here would leave dirty cache lines over the slot (pool slots
    // are GPU-write-only). Each crop starts at the 256-byte boundary at or
    // before the gap (the buffer binding offset rule the plane crops follow;
    // the gap end is 256-aligned already); the plane bytes that rounding
    // covers are written by the kernels afterwards, on the same queue.
    //
    // A pool slot that the kernels write in place remembers the layout whose
    // gaps it holds as zero (gpu_host_memory_zero_gap_layout): the kernels
    // never write the gaps, so a reused slot with the same layout skips the
    // fill. The record is cleared first and set only after the fill, so a
    // failed fill leaves no claim behind. Other destinations (the discrete
    // device output, whose copy carries the gaps into the slot, and the
    // temporary for non-slot callers) are filled on every decode.
    bool zero_plane_gaps(const uint8_t* slot, int width, int height) {
        const bool in_place_slot = !uses_device_output_ && temporary_.host == nullptr;
        const uint64_t layout_key =
            (static_cast<uint64_t>(static_cast<uint32_t>(width)) << 32) | static_cast<uint32_t>(height);
        if (in_place_slot && ceyx::gpu_host_memory_zero_gap_layout(slot) == layout_key) return true;
        if (temporary_.host == nullptr) ceyx::gpu_host_memory_set_zero_gap_layout(slot, 0);
        if (!fill_plane_gaps()) return false;
        if (in_place_slot) ceyx::gpu_host_memory_set_zero_gap_layout(slot, layout_key);
        return true;
    }

    bool fill_plane_gaps() {
        halide_buffer_t* frame = block();
        for (int index = 0; index < 3; ++index) {
            const int64_t end = layout_.offset[index] +
                                static_cast<int64_t>(layout_.width[index]) * layout_.height[index];
            const int64_t next = index < 2 ? layout_.offset[index + 1] : layout_.byte_count;
            if (next == end) continue;
            const int64_t start =
                end / ceyx::kYuv420PlaneAlignmentBytes * ceyx::kYuv420PlaneAlignmentBytes;
            // One byte row, the block's own shape (frame_view): a crop needs
            // the block's dimensionality.
            Buffer<uint8_t> gap(static_cast<uint8_t*>(nullptr), static_cast<int>(next - start), 1);
            halide_buffer_t* gap_buffer = gap.raw_buffer();
            gap_buffer->dim[0].min = static_cast<int32_t>(start);
            const int crop_rc = halide_device_crop(nullptr, frame, gap_buffer);
            gap_buffer->dim[0].min = 0;
            if (crop_rc != 0 || gap_buffer->device == 0) return false;
            const int fill_rc = ceyx_device_zero_fill(gap_buffer);
            report_cleanup_rc("gap crop release", halide_device_release_crop(nullptr, gap_buffer));
            if (fill_rc != 0) {
                fprintf(stderr, "[Stage4] yuv420 gap zero fill failed rc=%d (expected 0), bytes %lld..%lld\n",
                        fill_rc, static_cast<long long>(start), static_cast<long long>(next));
                return false;
            }
        }
        return true;
    }

    uint8_t* caller_ = nullptr;
    bool yuv420_ = false;
    const Stage4DeviceFrameConsumer* consumer_ = nullptr;
    int32_t output_blue_first_ = 0;
    size_t byte_count_ = 0;
    ceyx::GpuHostAllocation temporary_{};
    Buffer<uint8_t> slot_view_;
    Buffer<uint8_t> device_output_;
    std::optional<ceyx::RawDeviceArenaRegionBinding> device_output_binding_;
    Buffer<uint8_t> planes_[3];
    ceyx::Yuv420PlaneLayout layout_;
    bool uses_device_output_ = false;
    bool slot_is_bound_ = false;
    bool gpu_work_retired_ = false;
    bool ready_ = false;
};

// Stage3->Stage4 device handoff: Stage4 reads the Stage3 device buffer
// directly on every backend (the host planar repack is retired, see the note
// at the top of this file).
// R2 sized decode: src_w/src_h are the SOURCE crop extent (DefaultCropArea),
// dst_w/dst_h the requested OUTPUT extent. When they differ the pre-average
// scaled kernel runs; when equal the path is bit-identical to before.
//
// The distinction is load-bearing: the unscaled path crops the source to the
// DESTINATION extent, so feeding a small dst_w/dst_h without this split would
// silently emit a top-left CROP at exactly the requested size rather than a
// downscale.
bool runRenderStage4HalideAotFromDevice(halide_buffer_t* stage3_device_buf,
                                         float src_scale,
                                         int crop_l,
                                         int crop_t,
                                         int src_w,
                                         int src_h,
                                         int dst_w,
                                         int dst_h,
                                         const RenderParams& params,
                                         uint8_t* dst,
                                         DecodeContext* ctx,
                                         int32_t exif_orientation,
                                         ceyx::RawPersistentDeviceArena* persistent_device_arena,
                                         const FusedMosaicSource* fused_mosaic_source,
                                         int32_t output_format,
                                         const FusedLinearRgbSource* fused_linear_rgb_source,
                                         const Stage4DeviceFrameConsumer* device_frame_consumer) {
    // Plan section 1.6: reset before any validation or early return, so a
    // direct caller of this runner sees kNone rather than a reason inherited
    // from an earlier call on this thread.
    //
    // DEFENCE IN DEPTH ONLY — not the contract (fix cycle 2, blocker B-2).
    // A consumer reading the reason after a WHOLE PIPELINE cannot rely on this:
    // failures upstream of Stage4 return without ever entering a runner, so
    // nothing here executes and a stale reason would survive. Such readers must
    // call dngRenderStage4ResetFailureReason() themselves.
    g_stage4_failure_reason = Stage4FailureReason::kNone;
    // Lead-assigned scope addition: reset the device->host copy bracket on
    // every entry, same discipline as the failure reason above.
    g_last_device_to_host_copy_ms = 0.0;
    // Same reset discipline: a stale `true` from this lane's previous decode
    // would report a zero-copy decode that never happened.
    g_last_caller_destination_wrap_was_used = false;
    // Same discipline again. Without this reset a yuv420 decode that
    // returns early would report the PRECEDING rgba8 decode's scratch and
    // falsify that claim in the pessimistic direction; a decode that never reaches the
    // destination decision would report it in the optimistic one.
    g_last_rgba_scratch_bytes = 0;

    // Fused-route predicates, computed once. any_fused_source governs every
    // site whose behaviour is common to all fused kinds (scaled refusal, crop
    // as scalars, 2-D matrix shapes); fused_xtrans only selects the X-Trans
    // dispatch arms, which MUST be tested before the plain mosaic (Bayer) arms
    // or an X-Trans source would silently run the Bayer kernel with
    // red_x=red_y=0 and return success.
    const bool any_fused_source =
        (fused_mosaic_source != nullptr) || (fused_linear_rgb_source != nullptr);
    const bool fused_xtrans =
        (fused_mosaic_source != nullptr && fused_mosaic_source->xtrans_cfa != nullptr);
    // DNG Bayer: the source is the demosaic frame plus the exact warp; tested
    // before every other fused arm (the descriptor refuses X-Trans with it).
    const bool fused_exact_warp =
        (fused_mosaic_source != nullptr && fused_mosaic_source->exact_warp != nullptr);
    // On the fused route this buffer is a 2D CFA mosaic, not a 3D RGB16
    // frame, so the dimension floor differs. Everything else is validated
    // identically. Foveon fusion: the linear-RGB source is a flat 1-D frame.
    if (fused_mosaic_source && fused_linear_rgb_source) {
        return false;   // mutually exclusive descriptors
    }
    const int minimum_source_dimensions =
        fused_mosaic_source ? 2 : fused_linear_rgb_source ? 1 : 3;
    if (!stage3_device_buf ||
        stage3_device_buf->dimensions < minimum_source_dimensions ||
        // Exactly one destination: caller memory or a device-frame consumer.
        (dst == nullptr) == (device_frame_consumer == nullptr) || dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0) {
        return false;
    }
    if (fused_mosaic_source && !fused_exact_warp && !fused_mosaic_source->black_values) {
        return false;
    }
    if (fused_exact_warp && fused_xtrans) {
        return false;   // the exact warp source is Bayer only
    }
    if (fused_linear_rgb_source &&
        (!fused_linear_rgb_source->black_values ||
         stage3_device_buf->dimensions != 1 ||
         fused_linear_rgb_source->src_row_stride_elements <= 0)) {
        return false;
    }
    // The source element type picks each DNG kernel's twin, on both kernel
    // families: uint16 (scaled by src_scale) or float32 (a float or uint32
    // DNG's Stage 3 or Stage 2 mosaic, read unscaled; the _f32 kernels ignore
    // src_scale). Under no_asserts a kernel never checks its source type, so
    // any other type, or float32 on a RAW fused route (uint16 kernels only),
    // is refused here by name.
    const bool float_source = stage3_device_buf->type == halide_type_of<float>();
    if (!float_source && stage3_device_buf->type != halide_type_of<uint16_t>()) {
        fprintf(stderr, "[Stage4] source element type code %d bits %d: expected uint16 or float32\n",
                static_cast<int>(stage3_device_buf->type.code),
                static_cast<int>(stage3_device_buf->type.bits));
        return false;
    }
    if (float_source && any_fused_source && !fused_exact_warp) {
        fprintf(stderr, "[Stage4] float32 source on a RAW fused route: expected uint16 (only the DNG kernels read float32)\n");
        return false;
    }

    // The output-format decision, made ONCE here and read by the
    // destination, dispatch and copy-back blocks below.
    //
    // THE AXIS THIS BRANCHES ON IS FORMAT, NOT PLATFORM. Everything it gates is
    // gated identically on Metal and on Vulkan; there is no OS test and no
    // backend test anywhere in the yuv420 path. Both formats share one
    // destination (Stage4Destination): yuv420 planes are written in place at
    // their aligned offsets inside the same slot or device block.
    //
    // An unrecognised format is refused outright rather than silently decoded
    // as rgba8 — a caller that asked for 1.5 B/px and received 4 B/px would
    // overrun its own destination.
    const bool yuv420_output = (output_format == 1);  // kCeyxOutputFormatYuv420
    if (output_format != 0 && !yuv420_output) {
        return false;
    }
    // The fused yuv420 variant is implemented. The refusal that used to sit here
    // ("fused + yuv420 is not implemented") is gone together with the caller's
    // matching fusion-off condition in raw_gpu_pipeline.cpp -- they were always
    // a pair, and removing one alone would leave a path that silently
    // disagrees with the other. A fused yuv420 request now dispatches
    // raw_bayer_fused_render_yuv420 in both dispatch blocks below, on every
    // backend, selected by FORMAT and by the presence of fused_mosaic_source
    // and by nothing else.

    // Productionization plan section 1.3. dst_w/dst_h stay UNORIENTED; the
    // kernel writes an oriented dst and this is the only place the conversion
    // happens.
    const bool orient_transposes =
        ceyx_orientation_transposes_inline(exif_orientation);
    const int out_w_oriented = orient_transposes ? dst_h : dst_w;
    const int out_h_oriented = orient_transposes ? dst_w : dst_h;

    // Orientation stops here and only the six affine coefficients reach the
    // kernel; no branch of any kind survives into the GPU code.
    int32_t orient_coeffs[6];
    ceyx_orient_affine_coeffs(exif_orientation, dst_w, dst_h, orient_coeffs);

    // G-8: refuse src==dst and any overlap for EVERY orientation. The source
    // here is a device buffer, but it may also carry a host mirror; when it
    // does, the caller's dst must not alias it.
    //
    // S-2 (review): on a DEVICE-RESIDENT source the host pointer is null and
    // this check is UNREACHABLE BY CONSTRUCTION — and that is correct, not a
    // hole: with no host mirror there is no host memory for dst to alias, so
    // there is nothing to refuse. A G-8 overlap proof therefore passes a
    // host-backed source (the OpcodeList3 host step's shape).
    if (stage3_device_buf->host != nullptr && dst != nullptr) {
        const uint8_t* s = stage3_device_buf->host;
        const size_t src_bytes = stage3_device_buf->size_in_bytes();
        // The destination extent this check reasons about is FORMAT-
        // dependent. Keeping the *4 here would over-state the yuv420
        // destination by 2.67x and refuse decodes whose buffers do not
        // actually overlap.
        const int64_t dst_bytes_signed = ceyx::output_format_byte_count(
            output_format, out_w_oriented, out_h_oriented);
        if (dst_bytes_signed < 0) return false;
        const size_t dst_bytes = static_cast<size_t>(dst_bytes_signed);
        if (s < dst + dst_bytes && dst < s + src_bytes) {
            fprintf(stderr, "[Stage4] refusing overlapping src/dst (orientation %d)\n",
                    exif_orientation);
            // Plan section 1.6: publish WHY, so the FFI layer reports -402.
            g_stage4_failure_reason = Stage4FailureReason::kOverlap;
            return false;
        }
    }
#if defined(DNG_STAGE4_SPLIT_KERNEL)
    // Split-kernel (Vulkan) builds write the caller's RGBA buffer directly, not the arena.
    (void)ctx;
#endif

    const bool scaled = stage4ExtentIsScaled(src_w, src_h, dst_w, dst_h);
    // Scope boundary, enforced rather than documented: the fused kernel
    // covers the UNSCALED Stage-4 variant only. There is no fused _scaled or
    // _scaled_preavg archive, so a scaled request must REFUSE here rather than
    // silently crop (which would produce a wrong-sized image) or fall back to
    // the two-stage path (which would be an unannounced divergence). Callers
    // only pass a fused source on the unscaled path, so this is a structural
    // guard against a future caller widening the scope by accident.
    if (any_fused_source && scaled) {
        return false;
    }
    // Every non-fused scaled request is served on the device by a scaled
    // archive of the build's own Stage-4 family, in both formats:
    // dng_render_stage4_scaled_preavg(_yuv420) on the non-split family,
    // dng_render_stage4_split_scaled(_yuv420) on the split (Vulkan) family.
    // Both pairs use the same box-filter definition (dng_halide_utils.h).

#if defined(DNG_STAGE4_SPLIT_KERNEL)
    // Q2: these timepoints only feed the verbose-gated [Stage4-Perf] print
    // below; skip the clock reads entirely when not verbose. The real work
    // (delivery / device_free below) always runs regardless.
    const bool verbose_timing_fd = pipelineVerbose();
    auto t0_fd = verbose_timing_fd ? std::chrono::high_resolution_clock::now()
                                   : std::chrono::high_resolution_clock::time_point{};
    // Zero-copy device alias — bind the producer's Vulkan device
    // allocation directly as the kernel's flat-1D src: no host round trip.
    // The Vulkan runtime fork is synchronous per dispatch (halide_vulkan_run
    // waits on its lane fence, vk_submit_and_wait), so the Stage3/Stage2 producer kernel has
    // already finished — no extra sync needed.
    int sw = 0;
    int sh = 0;
    int src_row_stride_px = 0;
    int flat_len = 0;
    // The FUSED route's source is the 2-D CFA MOSAIC, not the 3-D
    // interleaved RGB16 Stage-3 frame, so none of the flat-1D reshape below
    // applies to it — raw_bayer_fused_render declares a 2-D `src` input on
    // every backend (RawBayerFusedRenderGenerator.cpp:84), and reading dim[2]
    // on a 2-dimensional buffer would be an out-of-bounds dim read. The mosaic
    // is passed WHOLE and the crop travels as crop_l/crop_t scalars, exactly as
    // on the non-split branch.
    const bool fused_route = any_fused_source;
    if (fused_linear_rgb_source) {
        // 1-D flat source: already the shape the kernel declares; sw/sh feed
        // only the non-fused split call and dim[1] does not exist here.
    } else if (fused_route) {
        sw = stage3_device_buf->dim[0].extent;
        sh = stage3_device_buf->dim[1].extent;
        if (sw <= 0 || sh <= 0) {
            return false;
        }
    } else {
        sw = stage3_device_buf->dim[0].extent;
        sh = stage3_device_buf->dim[1].extent;
        const int sp = stage3_device_buf->dim[2].extent;
        if (sp < 3) {
            return false;
        }
        const int s_row = stage3_device_buf->dim[1].stride;  // = row_stride_px * 3
        // Row-dense interleaved contract (same assumption the old host flatten
        // made, now guarded explicitly).
        if (s_row <= 0 || (s_row % 3) != 0 || sh <= 0) {
            return false;
        }
        src_row_stride_px = s_row / 3;
        flat_len = s_row * sh;                // elements in the flat plane
        if (scaled) {
            // The scaled kernel's box cells tile the SOURCE crop, so the
            // crop must lie inside the buffer (the non-split branch gets the
            // same guarantee from Buffer::crop). The kernel then receives the
            // crop extent where the 1:1 kernel receives the buffer extent.
            if (crop_l < 0 || crop_t < 0 || crop_l + src_w > sw ||
                crop_t + src_h > sh) {
                return false;
            }
            sw = src_w;
            sh = src_h;
        }
    }
    // Shallow flat-1D view borrowing the device handle at offset 0 — a pure
    // 3D→1D reshape of the same allocation; the crop is absorbed by the
    // kernel's crop_l/crop_t scalars, so no device_crop offset (and none of
    // Vulkan's descriptor-offset alignment constraints) is involved.
    // Deliberately a raw halide_buffer_t, NOT a Runtime::Buffer — Buffer's
    // decref() would device_free the borrowed handle on destruction.
    // ponytail: borrowed handle without retain. The borrow is sound because the
    // producer buffer is PER-DECODE: stage3_device_buf is owned by the calling
    // decode's DecodeContext (arena / handoff state), so no other
    // decode can observe or free it while this reshape aliases it, and its
    // lifetime is bounded by the caller's frame, which outlives this view.
    //
    // The ORIGINAL justification, now obsolete, was "decodes are single-flight
    // through this path" — i.e. the process-wide exclusive decode mutex. That
    // reason no longer holds: decodes take a
    // shared_lock and overlap by default. The borrow stays correct for the
    // per-decode-ownership reason above, NOT for mutual exclusion.
    //
    // Upgrade path unchanged: if a producer buffer ever becomes shared between
    // concurrent decodes, this must become halide_device_crop/release_crop.
    //
    // COVERAGE CAVEAT: this fused route is the Vulkan/split-kernel path, which
    // the round's gate set does not exercise — G0-G6 are macOS/Metal only. The
    // reasoning above is therefore not backed by a green gate on the platform
    // where this code actually runs. See gate-results.md section 6.5.
    halide_dimension_t flat_dim(0, flat_len, 1);
    halide_buffer_t src_flat = *stage3_device_buf;  // copies device + flags (device_dirty)
    if (!fused_route) {
        src_flat.dimensions = 1;
        src_flat.dim = &flat_dim;
    }
    // On the fused route src_flat stays the borrowed 2-D mosaic
    // view (dimensions/dim untouched, pointing at the producer buffer's own dim
    // array, whose lifetime bounds this call). The borrow discipline — raw
    // halide_buffer_t, never a Runtime::Buffer — is identical and holds for the
    // same reason stated above.
    if (src_flat.device == 0) {
        // Producer fell back to host memory — upload path (pre-G1 behavior
        // minus the redundant D2H, which is a no-op without a device buffer).
        if (!src_flat.host) {
            return false;
        }
        src_flat.set_host_dirty(true);
    }
    auto tcopy_fd = verbose_timing_fd ? std::chrono::high_resolution_clock::now()
                                      : std::chrono::high_resolution_clock::time_point{};  // d2h_src now ~0 (alias)
    auto t1_fd = verbose_timing_fd ? std::chrono::high_resolution_clock::now()
                                   : std::chrono::high_resolution_clock::time_point{};  // repack_src ~0 (O(1) reshape)
#else
    if (pipelineVerbose()) {
        fprintf(stderr, "[Stage4-Diag] non-split-kernel interleaved path ACTIVE (runRenderStage4HalideAotFromDevice)\n");
    }
    // Non-owning wrapper — do NOT call set_host_dirty; data is on the GPU.
    // Untyped: uint16 or float32, checked above.
    Buffer<> src_buf(*stage3_device_buf);
    // Every kernel of this family reads its source WHOLE at absolute
    // coordinates, the crop travelling as the crop_l/crop_t/src_w/src_h
    // scalars (the fused kernels: see FusedMosaicSource's comment — cropping
    // the mosaic would change the CFA phase and the boundary wrap). The kernels
    // read src(x + crop_l, y + crop_t) for x < src_w, y < src_h unchecked
    // (no_asserts), so the crop must lie inside the frame.
    if (!any_fused_source &&
        (crop_l < 0 || crop_t < 0 ||
         crop_l + src_w > stage3_device_buf->dim[0].extent ||
         crop_t + src_h > stage3_device_buf->dim[1].extent)) {
        fprintf(stderr, "[Stage4] source crop %d,%d %dx%d outside the %dx%d Stage-3 frame\n",
                crop_l, crop_t, src_w, src_h, stage3_device_buf->dim[0].extent,
                stage3_device_buf->dim[1].extent);
        return false;
    }
#endif

    // THE nine colour tables, packed once (packRenderTables).
    std::array<std::vector<float>, kPackedRenderTableCount> packed_pairs = packRenderTables(params);
    const auto table_view = [&](int index) {
        return Buffer<float>(packed_pairs[index].data(),
                             static_cast<int>(packed_pairs[index].size()));
    };
    Buffer<float> exp_buf = table_view(0);
    Buffer<float> tone_buf = table_view(1);
    Buffer<float> gamma_buf = table_view(2);
    Buffer<float> hs_table_buf = table_view(3);
    Buffer<float> hs_encode_buf = table_view(4);
    Buffer<float> hs_decode_buf = table_view(5);
    Buffer<float> look_table_buf = table_view(6);
    Buffer<float> look_encode_buf = table_view(7);
    Buffer<float> look_decode_buf = table_view(8);
    Buffer<float> cw_buf(const_cast<float*>(params.camera_white), 3);
#if defined(DNG_STAGE4_SPLIT_KERNEL)
    // dng_render_stage4_split declares the two matrices FLAT;
    // raw_bayer_fused_render declares them in the same 2-D shapes the
    // non-split Stage-4 family uses (RawBayerFusedRenderGenerator.cpp — one
    // generator, one signature, both backends). Only the declared shape
    // differs; the element data is identical.
    Buffer<float> c2r_buf =
        any_fused_source
            ? Buffer<float>(const_cast<float*>(params.camera_to_rgb), 3, 3)
            : Buffer<float>(const_cast<float*>(params.camera_to_rgb), 9);
    Buffer<float> r2f_buf =
        any_fused_source
            ? Buffer<float>(const_cast<float*>(params.rgb_to_final), 3, 3)
            : Buffer<float>(const_cast<float*>(params.rgb_to_final), 9);
#else
    Buffer<float> c2r_buf(const_cast<float*>(params.camera_to_rgb), 3, 3);
    Buffer<float> r2f_buf(const_cast<float*>(params.rgb_to_final), 3, 3);
#endif
    // ======================================================================
    // THE destination, one for both formats and both #if arms below
    // (Stage4Destination). rgba8 kernels write kernel_output(); yuv420 kernels
    // write the three plane views, laid out by ceyx::yuv420_plane_layout
    // (raw_ffi_api.h). Every plane is tightly packed: Buffer(ptr, w, h) gives
    // dim(0).stride == 1 and dim(1).stride == w, which is what the generator's
    // dim(0).set_stride(1) asserts on the kernel side.
    (void)ctx;
    Stage4Destination destination(dst, output_format, out_w_oriented, out_h_oriented,
                                  persistent_device_arena, device_frame_consumer);
    if (!destination.ready()) {
        fprintf(stderr, "[Stage4] destination could not be bound\n");
        g_stage4_failure_reason = Stage4FailureReason::kKernel;
        return false;
    }
    halide_buffer_t* rgba_kernel_output = destination.kernel_output();
    const int32_t output_blue_first = destination.output_blue_first();
    Buffer<uint8_t>& y_plane_buf = destination.plane(0);
    Buffer<uint8_t>& cb_plane_buf = destination.plane(1);
    Buffer<uint8_t>& cr_plane_buf = destination.plane(2);
    // The FULL CFA mosaic extents (the fused kernels' boundary wrap); unused
    // by every other kernel.
    const int mosaic_width = fused_mosaic_source ? stage3_device_buf->dim[0].extent : 0;
    const int mosaic_height = fused_mosaic_source ? stage3_device_buf->dim[1].extent : 0;
    g_last_caller_destination_wrap_was_used = destination.kernel_writes_caller_pages();
    noteStage4RgbaScratchBytes(destination.rgba_scratch_bytes());

    // The twelve parameter buffers come from the lane's parameter cache on
    // every backend: a hit binds the cached device buffer (no upload, no
    // wait); a miss fills a fresh one once. The DNG and RAW routes share the
    // lane's cache; entries are keyed on content, so alternating routes stay
    // correct. A null cache or a refused bind leaves that buffer host-dirty,
    // and Halide uploads it as before.
    ceyx::RenderParameterUploadCache* param_cache =
        ceyx::render_parameter_cache_for_current_lane();
    // Cached device buffers belong to the cache: every bound buffer is
    // detached (never device-freed) on every return path.
    struct ParameterCacheDetachGuard {
        halide_buffer_t* bound[ceyx::kRenderParameterBufferCount] = {};
        size_t count = 0;
        ~ParameterCacheDetachGuard() {
            for (size_t i = 0; i < count; ++i) {
                ceyx::gpu_device_allocation_detach(bound[i]);
            }
        }
    } parameter_cache_detach_guard;
    const auto bind_parameter = [&](ceyx::RenderParameterBufferIdentity identity,
                                    halide_buffer_t* raw) {
        if (param_cache != nullptr &&
            param_cache->bind_parameter_buffer(identity, raw->host, raw->size_in_bytes(), raw)) {
            parameter_cache_detach_guard.bound[parameter_cache_detach_guard.count++] = raw;
            return;
        }
        raw->set_host_dirty(true);
    };
    using Identity = ceyx::RenderParameterBufferIdentity;
    bind_parameter(Identity::kExposureRamp, exp_buf.raw_buffer());
    bind_parameter(Identity::kToneCurve, tone_buf.raw_buffer());
    bind_parameter(Identity::kEncodeGamma, gamma_buf.raw_buffer());
    bind_parameter(Identity::kCameraWhite, cw_buf.raw_buffer());
    bind_parameter(Identity::kCameraToRgb, c2r_buf.raw_buffer());
    bind_parameter(Identity::kRgbToFinal, r2f_buf.raw_buffer());
    bind_parameter(Identity::kHueSaturationTable, hs_table_buf.raw_buffer());
    bind_parameter(Identity::kHueSaturationEncode, hs_encode_buf.raw_buffer());
    bind_parameter(Identity::kHueSaturationDecode, hs_decode_buf.raw_buffer());
    bind_parameter(Identity::kLookTable, look_table_buf.raw_buffer());
    bind_parameter(Identity::kLookEncode, look_encode_buf.raw_buffer());
    bind_parameter(Identity::kLookDecode, look_decode_buf.raw_buffer());

    // ======================================================================
    // THE segmented Stage-4 dispatch (gpu_segmented_dispatch.h), one call per
    // runner call on every backend. When every binding fits the device limit
    // the plan is one tile and the kernel receives the buffers above
    // unchanged: today's dispatch. Otherwise the oriented output is cut into
    // tiles; each tile binds the rows (flat sources: elements) of the source
    // that its pixels read, and its own crop of the destination. The family
    // arms below choose only the source buffer and the kernel chain.
    //
    // A tile's pixels read the source through the orientation affine (and the
    // box filter on scaled kernels) from the tile grown to the 32-pixel GPU
    // block grid of its origin: a block may evaluate its colour producer past
    // the tile's last row/column (the yuv420 colour block covers 32x32 luma,
    // rgba8 blocks are 16x16), so the source region covers whole blocks.
    constexpr int64_t kStage4BlockFootprint = 32;
    const auto stage4_round_up = [](int64_t value, int64_t step) {
        return (value + step - 1) / step * step;
    };
    const auto stage4_source_rect = [&](const ceyx::GpuRect& tile) {
        const ceyx::GpuRect grown{
            tile.x0, tile.y0,
            std::min<int64_t>(tile.x0 + stage4_round_up(tile.x1 - tile.x0, kStage4BlockFootprint),
                              out_w_oriented),
            std::min<int64_t>(tile.y0 + stage4_round_up(tile.y1 - tile.y0, kStage4BlockFootprint),
                              out_h_oriented)};
        const ceyx::GpuRect unoriented =
            ceyx::gpu_region_orient_source(grown, orient_coeffs, dst_w, dst_h);
        return scaled ? ceyx::gpu_region_box_source(unoriented, src_w, src_h, dst_w, dst_h)
                      : unoriented;
    };
    // `source` is the buffer the chosen kernel reads: the 2-D CFA mosaic
    // (fused Bayer / X-Trans: demosaic taps and CFA wraps over the FULL
    // mosaic), a flat 1-D interleaved RGB frame with `flat_row_elements`
    // elements per row (fused linear RGB; split Stage 3), or the 3-D Stage-3
    // frame. All read at absolute coordinates offset by crop_l/crop_t.
    // The absolute (uncropped) Stage-3 rect a tile's pixels read.
    const auto stage3_region = [&](const ceyx::GpuRect& tile) {
        const ceyx::GpuRect source_rect = stage4_source_rect(tile);
        return ceyx::GpuRect{source_rect.x0 + crop_l, source_rect.y0 + crop_t,
                             source_rect.x1 + crop_l, source_rect.y1 + crop_t};
    };
    // The exact warp source: the demosaic frame region a tile's warp taps read
    // (the kernel's tap_* inputs), from the same planner as dng_demosaic_warp.
    const auto exact_warp_taps = [&](const ceyx::GpuRect& tile) {
        return exactWarpTapRegion(*fused_mosaic_source->exact_warp, stage3_region(tile));
    };
    const auto run_stage4_segmented = [&](const char* kernel, halide_buffer_t* source,
                                          int64_t flat_row_elements,
                                          const auto& stage4_kernel) -> int {
        const auto source_region = [&, source, flat_row_elements](const ceyx::GpuRect& tile) {
            const ceyx::GpuRect absolute_rect = stage3_region(tile);
            if (fused_exact_warp) {
                // 3x3 bilinear taps of the demosaic frame, CFA repeat 2.
                return ceyx::gpu_region_expand_cfa(exactWarpDemosaicFrame(exact_warp_taps(tile)), 1, 2,
                                                   mosaic_width, mosaic_height);
            }
            if (fused_mosaic_source != nullptr) {
                // 3x3 Bayer taps (repeat 2), 5x5 X-Trans window (repeat 6).
                return fused_xtrans ? ceyx::gpu_region_expand_cfa(absolute_rect, 2, 6, mosaic_width, mosaic_height)
                                    : ceyx::gpu_region_expand_cfa(absolute_rect, 1, 2, mosaic_width, mosaic_height);
            }
            if (source->dimensions == 1) {
                return ceyx::GpuRect{absolute_rect.y0 * flat_row_elements + absolute_rect.x0 * 3, 0,
                                     (absolute_rect.y1 - 1) * flat_row_elements + (absolute_rect.x1 - 1) * 3 + 3, 1};
            }
            return absolute_rect;
        };
        ceyx::GpuBindingLimits limits;
        // A failed query leaves the floor alignment for the granules below;
        // gpu_run_segmented repeats the query and refuses the dispatch.
        (void)ceyx::gpu_binding_limits(&limits);
        ceyx::GpuSegmentRequest request;
        request.kernel = kernel;
        request.domain = {0, 0, out_w_oriented, out_h_oriented};
        request.segmented.push_back({source, ceyx::GpuBindingRole::kInput, source_region});
        if (yuv420_output) {
            // Every plane crop starts on an aligned byte: luma rows/columns
            // and the halved chroma ones, origins even.
            const ceyx::Yuv420PlaneLayout layout =
                ceyx::yuv420_plane_layout(out_w_oriented, out_h_oriented);
            const int64_t luma_rows = ceyx::gpu_segment_alignment_granule(layout.width[0], limits);
            const int64_t chroma_rows = ceyx::gpu_segment_alignment_granule(layout.width[1], limits);
            request.granule_y = std::lcm(std::lcm<int64_t>(2, luma_rows), 2 * chroma_rows);
            request.granule_x = 2 * ceyx::gpu_segment_alignment_granule(1, limits);
            const auto luma = [](const ceyx::GpuRect& tile) { return tile; };
            const auto chroma = [](const ceyx::GpuRect& tile) {
                return ceyx::GpuRect{tile.x0 / 2, tile.y0 / 2, (tile.x1 + 1) / 2, (tile.y1 + 1) / 2};
            };
            request.segmented.push_back({y_plane_buf.raw_buffer(), ceyx::GpuBindingRole::kOutput, luma});
            request.segmented.push_back({cb_plane_buf.raw_buffer(), ceyx::GpuBindingRole::kOutput, chroma});
            request.segmented.push_back({cr_plane_buf.raw_buffer(), ceyx::GpuBindingRole::kOutput, chroma});
        } else {
            request.granule_y = ceyx::gpu_segment_alignment_granule(int64_t{out_w_oriented} * 4, limits);
            request.granule_x = ceyx::gpu_segment_alignment_granule(4, limits);
            request.segmented.push_back({rgba_kernel_output, ceyx::GpuBindingRole::kOutput,
                                         [](const ceyx::GpuRect& tile) { return tile; }});
        }
        for (halide_buffer_t* table :
             {exp_buf.raw_buffer(), tone_buf.raw_buffer(), gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(), c2r_buf.raw_buffer(), r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(), hs_encode_buf.raw_buffer(), hs_decode_buf.raw_buffer(),
              look_table_buf.raw_buffer(), look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer()}) {
            request.fixed.push_back(table);
        }
        if (fused_exact_warp) {
            addExactWarpFixedBindings(request, *fused_mosaic_source->exact_warp);
            // The demosaic frame the kernel allocates (compute_root) per tile.
            request.internal_bytes = [&](const ceyx::GpuRect& tile) {
                return exactWarpDemosaicFrameBytes(exact_warp_taps(tile),
                                                   static_cast<uint32_t>(stage3_device_buf->type.bytes()));
            };
        }
        return ceyx::gpu_run_segmented(
            request, [&](const ceyx::GpuRect& tile, halide_buffer_t* const* crops) -> int {
                const ExactWarpTapRegion taps = fused_exact_warp ? exact_warp_taps(tile) : ExactWarpTapRegion{};
                if (!yuv420_output) {
                    return stage4_kernel(crops[0], crops[1], nullptr, nullptr, nullptr, 0, 0, taps);
                }
                // The yuv420 kernels index every plane from 0 and take the
                // tile origin as scalars (ceyx_yuv420_write.h): the crop
                // keeps its device offset, its minimum goes back to 0, as
                // for the whole-frame plane views (Stage4Destination).
                for (int plane = 1; plane <= 3; ++plane) {
                    crops[plane]->dim[0].min = 0;
                    crops[plane]->dim[1].min = 0;
                }
                return stage4_kernel(crops[0], nullptr, crops[1], crops[2], crops[3],
                                     static_cast<int>(tile.x0), static_cast<int>(tile.y0), taps);
            });
    };

    // The DNG Bayer warp fused entries, the same call in both kernel families
    // below: dng_bayer_warp_fused_render's argument list is
    // raw_bayer_fused_render's with the source's warp inputs in place of the
    // black tile and range.
    const auto bayer_warp_fused_render = [&](halide_buffer_t* const stage4_src,
                                             halide_buffer_t* const stage4_rgba,
                                             halide_buffer_t* const stage4_y_plane,
                                             halide_buffer_t* const stage4_cb_plane,
                                             halide_buffer_t* const stage4_cr_plane,
                                             const int stage4_tile_x0,
                                             const int stage4_tile_y0,
                                             const ExactWarpTapRegion& taps) -> int {
        const ExactWarpKernelArguments warp = exactWarpKernelArguments(*fused_mosaic_source->exact_warp);
        if (yuv420_output) {
            const auto fused_yuv420_entry = float_source ? dng_bayer_warp_fused_render_yuv420_f32
                                                         : dng_bayer_warp_fused_render_yuv420;
            return fused_yuv420_entry(
                stage4_src, fused_mosaic_source->red_x, fused_mosaic_source->red_y,
                warp.params, warp.mode, warp.row_terms, warp.column_terms, warp.tile_bounds,
                taps.x_min, taps.x_max, taps.y_min, taps.y_max,
                crop_l, crop_t, src_w, src_h, src_scale,
                orient_coeffs[0], orient_coeffs[1], orient_coeffs[2],
                orient_coeffs[3], orient_coeffs[4], orient_coeffs[5],
                exp_buf.raw_buffer(), tone_buf.raw_buffer(), gamma_buf.raw_buffer(),
                cw_buf.raw_buffer(), c2r_buf.raw_buffer(), r2f_buf.raw_buffer(),
                hs_table_buf.raw_buffer(), hs_encode_buf.raw_buffer(), hs_decode_buf.raw_buffer(),
                params.huesat_hue_div, params.huesat_sat_div, params.huesat_val_div,
                params.huesat_has_table, params.huesat_has_encoding,
                look_table_buf.raw_buffer(), look_encode_buf.raw_buffer(), look_decode_buf.raw_buffer(),
                params.look_hue_div, params.look_sat_div, params.look_val_div,
                params.look_has_table, params.look_has_encoding,
                mosaic_width, mosaic_height, out_w_oriented, out_h_oriented,
                stage4_tile_x0, stage4_tile_y0,
                stage4_y_plane, stage4_cb_plane, stage4_cr_plane);
        }
        const auto fused_entry = float_source ? dng_bayer_warp_fused_render_f32
                                              : dng_bayer_warp_fused_render;
        return fused_entry(
            stage4_src, fused_mosaic_source->red_x, fused_mosaic_source->red_y,
            warp.params, warp.mode, warp.row_terms, warp.column_terms, warp.tile_bounds,
            taps.x_min, taps.x_max, taps.y_min, taps.y_max,
            crop_l, crop_t, src_w, src_h, src_scale,
            orient_coeffs[0], orient_coeffs[1], orient_coeffs[2],
            orient_coeffs[3], orient_coeffs[4], orient_coeffs[5],
            exp_buf.raw_buffer(), tone_buf.raw_buffer(), gamma_buf.raw_buffer(),
            cw_buf.raw_buffer(), c2r_buf.raw_buffer(), r2f_buf.raw_buffer(),
            hs_table_buf.raw_buffer(), hs_encode_buf.raw_buffer(), hs_decode_buf.raw_buffer(),
            params.huesat_hue_div, params.huesat_sat_div, params.huesat_val_div,
            params.huesat_has_table, params.huesat_has_encoding,
            look_table_buf.raw_buffer(), look_encode_buf.raw_buffer(), look_decode_buf.raw_buffer(),
            params.look_hue_div, params.look_sat_div, params.look_val_div,
            params.look_has_table, params.look_has_encoding,
            output_blue_first, mosaic_width, mosaic_height, stage4_rgba);
    };

#if defined(DNG_STAGE4_SPLIT_KERNEL)
    // G2: dst_width scalar retired — the RGBA dst buffer extents carry the
    // output geometry.
    // The FUSED dispatch arm on the SPLIT (Vulkan) branch.
    // Selected by the presence of fused_mosaic_source and by nothing else —
    // the identical selector the non-split arm uses, which is what makes the
    // route parity rather than platform divergence (repo rule: no multi-platform
    // implementation forking). raw_bayer_fused_render is ONE archive built for
    // every backend from one generator (halide_aot.cmake:178-190,
    // ffi.cmake:59), so the argument list below is the non-split arm's verbatim,
    // with the same interleaved RGBA8 destination.
    //
    // src_flat on this route is the borrowed 2-D CFA mosaic (see the
    // fused_route block above), passed WHOLE with the crop travelling as the
    // crop_l/crop_t/src_w/src_h scalars.
    Buffer<float> fused_black_buf;
    Buffer<int32_t> fused_cfa_buf;
    if (fused_mosaic_source) {
        fused_black_buf = Buffer<float>(
            const_cast<float*>(fused_mosaic_source->black_values),
            fused_mosaic_source->black_width,
            fused_mosaic_source->black_height);
        fused_black_buf.set_host_dirty();
        if (fused_mosaic_source->xtrans_cfa) {
            // 6x6 row-major tile; dim 0 stride 1 matches the kernel's
            // cfa(x % 6, y % 6) indexing (same wrap as runXTransBranch's
            // two-stage cfa_buf).
            fused_cfa_buf = Buffer<int32_t>(
                const_cast<int32_t*>(fused_mosaic_source->xtrans_cfa), 6, 6);
            fused_cfa_buf.set_host_dirty();
        }
    }
    // Foveon fusion: the linear-RGB kernel's black is 3 per-component
    // entries, 1-D (not a 2-D repeat tile).
    Buffer<float> fused_linear_black_buf;
    if (fused_linear_rgb_source) {
        fused_linear_black_buf = Buffer<float>(
            const_cast<float*>(fused_linear_rgb_source->black_values), 3);
        fused_linear_black_buf.set_host_dirty();
    }
    // The yuv420 dispatch arm of the SPLIT family. Selected by FORMAT and
    // by nothing else — the same selector the non-split arm below uses, which
    // is what keeps this parity rather than a platform fork. The argument list
    // is dng_render_stage4_split's verbatim; only the destination differs (three
    // plane buffers instead of one interleaved RGBA8 buffer), because both
    // kernels are generated from the same shared colour body
    // (dng_render_stage4_expr.h, through dng_render_stage4_split_expr.h).
    // Fused AND yuv420 -- the fused kernel's own plane-writing
    // entry. Tested FIRST because it is the intersection of the two selectors
    // below; both of those remain exactly as they were for the other three
    // combinations. The argument list is raw_bayer_fused_render's verbatim with
    // the single interleaved destination replaced by the three plane views, and
    // both entries come from one generator file sharing one colour body and one
    // plane-write body.
    // Each DNG Stage-4 kernel and its float32 twin share every argument;
    // the source element type picks one (float_source above).
    const auto stage4_split_scaled_yuv420_entry =
        float_source ? dng_render_stage4_split_scaled_yuv420_f32 : dng_render_stage4_split_scaled_yuv420;
    const auto stage4_split_yuv420_entry =
        float_source ? dng_render_stage4_split_yuv420_f32 : dng_render_stage4_split_yuv420;
    const auto stage4_split_scaled_entry =
        float_source ? dng_render_stage4_split_scaled_f32 : dng_render_stage4_split_scaled;
    const auto stage4_split_entry = float_source ? dng_render_stage4_split_f32 : dng_render_stage4_split;
    const auto stage4_kernel = [&](halide_buffer_t* const stage4_src,
                                   halide_buffer_t* const stage4_rgba,
                                   halide_buffer_t* const stage4_y_plane,
                                   halide_buffer_t* const stage4_cb_plane,
                                   halide_buffer_t* const stage4_cr_plane,
                                   const int stage4_tile_x0,
                                   const int stage4_tile_y0,
                                   const ExactWarpTapRegion& stage4_taps) -> int {
        return
        fused_exact_warp
        ? bayer_warp_fused_render(stage4_src, stage4_rgba, stage4_y_plane, stage4_cb_plane,
                                  stage4_cr_plane, stage4_tile_x0, stage4_tile_y0, stage4_taps)
        : (yuv420_output && fused_xtrans)
        ? raw_xtrans_fused_render_yuv420(
              stage4_src,
              fused_cfa_buf.raw_buffer(),
              fused_black_buf.raw_buffer(),
              fused_mosaic_source->inv_range,
              crop_l, crop_t, src_w, src_h,
              src_scale,
              orient_coeffs[0], orient_coeffs[1],
              orient_coeffs[2], orient_coeffs[3],
              orient_coeffs[4], orient_coeffs[5],
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              mosaic_width, mosaic_height, out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
              stage4_y_plane,
              stage4_cb_plane,
              stage4_cr_plane)
        : (yuv420_output && fused_linear_rgb_source)
        ? raw_linear_rgb_fused_render_yuv420(
              stage4_src,
              fused_linear_black_buf.raw_buffer(),
              fused_linear_rgb_source->inv_range,
              fused_linear_rgb_source->src_row_stride_elements,
              crop_l, crop_t, src_w, src_h,
              src_scale,
              orient_coeffs[0], orient_coeffs[1],
              orient_coeffs[2], orient_coeffs[3],
              orient_coeffs[4], orient_coeffs[5],
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
              stage4_y_plane,
              stage4_cb_plane,
              stage4_cr_plane)
        : (yuv420_output && fused_mosaic_source)
        ? raw_bayer_fused_render_yuv420(
              stage4_src,
              fused_mosaic_source->red_x,
              fused_mosaic_source->red_y,
              fused_black_buf.raw_buffer(),
              fused_mosaic_source->inv_range,
              crop_l, crop_t, src_w, src_h,
              src_scale,
              orient_coeffs[0], orient_coeffs[1],
              orient_coeffs[2], orient_coeffs[3],
              orient_coeffs[4], orient_coeffs[5],
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              mosaic_width, mosaic_height, out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
              stage4_y_plane,
              stage4_cb_plane,
              stage4_cr_plane)
        // Scaled AND yuv420: the split family's sized-decode plane entry,
        // ordered before the 1:1 yuv420 arm for the same reason the non-split
        // branch orders its scaled yuv420 arm first. sw/sh are the SOURCE crop
        // extent here and dst_w/dst_h the UNORIENTED output size, the same
        // geometry dng_render_stage4_scaled_preavg_yuv420 receives.
        : (yuv420_output && scaled)
        ? stage4_split_scaled_yuv420_entry(
              stage4_src,
              sw,
              sh,
              src_row_stride_px,
              crop_l,
              crop_t,
              src_scale,
              orient_coeffs[0], orient_coeffs[1], orient_coeffs[2],
              orient_coeffs[3], orient_coeffs[4], orient_coeffs[5],
              dst_w,
              dst_h,
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
              stage4_y_plane,
              stage4_cb_plane,
              stage4_cr_plane)
        : yuv420_output
        ? stage4_split_yuv420_entry(
              stage4_src,
              sw,
              sh,
              src_row_stride_px,
              crop_l,
              crop_t,
              src_scale,
              orient_coeffs[0], orient_coeffs[1], orient_coeffs[2],
              orient_coeffs[3], orient_coeffs[4], orient_coeffs[5],
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
              stage4_y_plane,
              stage4_cb_plane,
              stage4_cr_plane)
        : fused_xtrans
        ? raw_xtrans_fused_render(stage4_src,
                                  fused_cfa_buf.raw_buffer(),
                                  fused_black_buf.raw_buffer(),
                                  fused_mosaic_source->inv_range,
                                  crop_l, crop_t, src_w, src_h,
                                  src_scale,
                                  orient_coeffs[0], orient_coeffs[1],
                                  orient_coeffs[2], orient_coeffs[3],
                                  orient_coeffs[4], orient_coeffs[5],
                                  exp_buf.raw_buffer(),
                                  tone_buf.raw_buffer(),
                                  gamma_buf.raw_buffer(),
                                  cw_buf.raw_buffer(),
                                  c2r_buf.raw_buffer(),
                                  r2f_buf.raw_buffer(),
                                  hs_table_buf.raw_buffer(),
                                  hs_encode_buf.raw_buffer(),
                                  hs_decode_buf.raw_buffer(),
                                  params.huesat_hue_div,
                                  params.huesat_sat_div,
                                  params.huesat_val_div,
                                  params.huesat_has_table,
                                  params.huesat_has_encoding,
                                  look_table_buf.raw_buffer(),
                                  look_encode_buf.raw_buffer(),
                                  look_decode_buf.raw_buffer(),
                                  params.look_hue_div,
                                  params.look_sat_div,
                                  params.look_val_div,
                                  params.look_has_table,
                                  params.look_has_encoding,
                                  output_blue_first, mosaic_width, mosaic_height, stage4_rgba)
        : fused_linear_rgb_source
        ? raw_linear_rgb_fused_render(
              stage4_src,
              fused_linear_black_buf.raw_buffer(),
              fused_linear_rgb_source->inv_range,
              fused_linear_rgb_source->src_row_stride_elements,
              crop_l, crop_t, src_w, src_h,
              src_scale,
              orient_coeffs[0], orient_coeffs[1],
              orient_coeffs[2], orient_coeffs[3],
              orient_coeffs[4], orient_coeffs[5],
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              output_blue_first, stage4_rgba)
        : fused_mosaic_source
        ? raw_bayer_fused_render(stage4_src,
                                 fused_mosaic_source->red_x,
                                 fused_mosaic_source->red_y,
                                 fused_black_buf.raw_buffer(),
                                 fused_mosaic_source->inv_range,
                                 crop_l, crop_t, src_w, src_h,
                                 src_scale,
                                 // Six affine coefficients immediately
                                 // after src_scale, same order and meaning as
                                 // in the split kernel call below.
                                 orient_coeffs[0], orient_coeffs[1],
                                 orient_coeffs[2], orient_coeffs[3],
                                 orient_coeffs[4], orient_coeffs[5],
                                 exp_buf.raw_buffer(),
                                 tone_buf.raw_buffer(),
                                 gamma_buf.raw_buffer(),
                                 cw_buf.raw_buffer(),
                                 c2r_buf.raw_buffer(),
                                 r2f_buf.raw_buffer(),
                                 hs_table_buf.raw_buffer(),
                                 hs_encode_buf.raw_buffer(),
                                 hs_decode_buf.raw_buffer(),
                                 params.huesat_hue_div,
                                 params.huesat_sat_div,
                                 params.huesat_val_div,
                                 params.huesat_has_table,
                                 params.huesat_has_encoding,
                                 look_table_buf.raw_buffer(),
                                 look_encode_buf.raw_buffer(),
                                 look_decode_buf.raw_buffer(),
                                 params.look_hue_div,
                                 params.look_sat_div,
                                 params.look_val_div,
                                 params.look_has_table,
                                 params.look_has_encoding,
                                 output_blue_first, mosaic_width, mosaic_height, stage4_rgba)
        // Scaled RGBA8: same geometry as the scaled yuv420 arm above.
        : scaled
        ? stage4_split_scaled_entry(
              stage4_src,
              sw,
              sh,
              src_row_stride_px,
              crop_l,
              crop_t,
              src_scale,
              orient_coeffs[0], orient_coeffs[1], orient_coeffs[2],
              orient_coeffs[3], orient_coeffs[4], orient_coeffs[5],
              dst_w,
              dst_h,
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              output_blue_first, stage4_rgba)
        : stage4_split_entry(
        stage4_src,
        sw,
        sh,
        src_row_stride_px,
        crop_l,
        crop_t,
        src_scale,
        // The six affine coefficients sit immediately after src_scale in
        // every Stage4 kernel family. No orientation value reaches the kernel.
        orient_coeffs[0], orient_coeffs[1], orient_coeffs[2],
        orient_coeffs[3], orient_coeffs[4], orient_coeffs[5],
        exp_buf.raw_buffer(),
        tone_buf.raw_buffer(),
        gamma_buf.raw_buffer(),
        cw_buf.raw_buffer(),
        c2r_buf.raw_buffer(),
        r2f_buf.raw_buffer(),
        hs_table_buf.raw_buffer(),
        hs_encode_buf.raw_buffer(),
        hs_decode_buf.raw_buffer(),
        params.huesat_hue_div,
        params.huesat_sat_div,
        params.huesat_val_div,
        params.huesat_has_table,
        params.huesat_has_encoding,
        look_table_buf.raw_buffer(),
        look_encode_buf.raw_buffer(),
        look_decode_buf.raw_buffer(),
        params.look_hue_div,
        params.look_sat_div,
        params.look_val_div,
        params.look_has_table,
        params.look_has_encoding,
        output_blue_first, stage4_rgba);
    };
    // The kernel the chain above selects, for the segmentation log only.
    const char* const stage4_kernel_name =
        (yuv420_output && fused_exact_warp)
            ? (float_source ? "dng_bayer_warp_fused_render_yuv420_f32" : "dng_bayer_warp_fused_render_yuv420")
        : fused_exact_warp ? (float_source ? "dng_bayer_warp_fused_render_f32" : "dng_bayer_warp_fused_render")
        : (yuv420_output && fused_xtrans) ? "raw_xtrans_fused_render_yuv420"
        : (yuv420_output && fused_linear_rgb_source) ? "raw_linear_rgb_fused_render_yuv420"
        : (yuv420_output && fused_mosaic_source) ? "raw_bayer_fused_render_yuv420"
        : (yuv420_output && scaled) ? (float_source ? "dng_render_stage4_split_scaled_yuv420_f32" : "dng_render_stage4_split_scaled_yuv420")
        : yuv420_output ? (float_source ? "dng_render_stage4_split_yuv420_f32" : "dng_render_stage4_split_yuv420")
        : fused_xtrans ? "raw_xtrans_fused_render"
        : fused_linear_rgb_source ? "raw_linear_rgb_fused_render"
        : fused_mosaic_source ? "raw_bayer_fused_render"
        : scaled ? (float_source ? "dng_render_stage4_split_scaled_f32" : "dng_render_stage4_split_scaled")
        : float_source ? "dng_render_stage4_split_f32" : "dng_render_stage4_split";
    const int result = run_stage4_segmented(
        stage4_kernel_name, &src_flat,
        fused_linear_rgb_source ? int64_t{fused_linear_rgb_source->src_row_stride_elements}
                                : int64_t{src_row_stride_px} * 3,
        stage4_kernel);
    auto t2_fd = verbose_timing_fd ? std::chrono::high_resolution_clock::now()
                                   : std::chrono::high_resolution_clock::time_point{};
#else
    // The FUSED Bayer demosaic+render kernel. Selected by the
    // presence of fused_mosaic_source and by nothing else -- no platform guard,
    // no OS test. The fused archive's argument tail from src_scale onward is
    // IDENTICAL to dng_render_stage4's, which is what lets this be one extra
    // dispatch arm rather than a parallel copy of this whole function: every
    // buffer above, the per-lane parameter upload cache, the destination
    // decision, the device sync, the D2H bracket and the
    // failure-reason publication below are shared verbatim.
    //
    // src_buf here is the CFA MOSAIC, uncropped; crop_l/crop_t and the CROPPED
    // extents travel as scalars so the kernel reproduces the two-stage
    // semantics exactly (demosaic over the full plane, clamp against the crop).
    Buffer<float> fused_black_buf;
    Buffer<int32_t> fused_cfa_buf;
    if (fused_mosaic_source) {
        fused_black_buf = Buffer<float>(
            const_cast<float*>(fused_mosaic_source->black_values),
            fused_mosaic_source->black_width,
            fused_mosaic_source->black_height);
        fused_black_buf.set_host_dirty();
        if (fused_mosaic_source->xtrans_cfa) {
            // 6x6 row-major tile; dim 0 stride 1 matches the kernel's
            // cfa(x % 6, y % 6) indexing (same wrap as runXTransBranch's
            // two-stage cfa_buf).
            fused_cfa_buf = Buffer<int32_t>(
                const_cast<int32_t*>(fused_mosaic_source->xtrans_cfa), 6, 6);
            fused_cfa_buf.set_host_dirty();
        }
    }
    // Foveon fusion: the linear-RGB kernel's black is 3 per-component
    // entries, 1-D (not a 2-D repeat tile).
    Buffer<float> fused_linear_black_buf;
    if (fused_linear_rgb_source) {
        fused_linear_black_buf = Buffer<float>(
            const_cast<float*>(fused_linear_rgb_source->black_values), 3);
        fused_linear_black_buf.set_host_dirty();
    }
    // R2 sized decode: identical argument tail, two kernels. The scaled kernel
    // takes dst_w/dst_h as explicit scalars so its box geometry never depends
    // on output bounds inference. scaled==false reproduces the previous call
    // exactly.
    // The yuv420 dispatch arm of the NON-SPLIT family, mirroring the split
    // arm above. Selected by FORMAT and by nothing else. The argument list is
    // dng_render_stage4's verbatim; only the destination differs, because both
    // kernels come from the same colour body (dng_render_stage4_expr.h).
    //
    // Fused AND yuv420, the non-split family's copy of the split
    // arm's new branch above -- same selector, same order, same argument list
    // modulo this family's source buffer. Neither is a platform guard: both
    // branches exist on both families and are chosen by format alone.
    // Each DNG Stage-4 kernel and its float32 twin share every argument;
    // the source element type picks one (float_source above).
    const auto stage4_scaled_yuv420_entry =
        float_source ? dng_render_stage4_scaled_preavg_yuv420_f32 : dng_render_stage4_scaled_preavg_yuv420;
    const auto stage4_yuv420_entry =
        float_source ? dng_render_stage4_yuv420_f32 : dng_render_stage4_yuv420;
    const auto stage4_scaled_entry =
        float_source ? dng_render_stage4_scaled_preavg_f32 : dng_render_stage4_scaled_preavg;
    const auto stage4_entry = float_source ? dng_render_stage4_f32 : dng_render_stage4;
    const auto stage4_kernel = [&](halide_buffer_t* const stage4_src,
                                   halide_buffer_t* const stage4_rgba,
                                   halide_buffer_t* const stage4_y_plane,
                                   halide_buffer_t* const stage4_cb_plane,
                                   halide_buffer_t* const stage4_cr_plane,
                                   const int stage4_tile_x0,
                                   const int stage4_tile_y0,
                                   const ExactWarpTapRegion& stage4_taps) -> int {
        return
        fused_exact_warp
        ? bayer_warp_fused_render(stage4_src, stage4_rgba, stage4_y_plane, stage4_cb_plane,
                                  stage4_cr_plane, stage4_tile_x0, stage4_tile_y0, stage4_taps)
        : (yuv420_output && fused_xtrans)
        ? raw_xtrans_fused_render_yuv420(stage4_src,
                                         fused_cfa_buf.raw_buffer(),
                                         fused_black_buf.raw_buffer(),
                                         fused_mosaic_source->inv_range,
                                         crop_l, crop_t, src_w, src_h,
                                         src_scale,
                                         orient_coeffs[0], orient_coeffs[1],
                                         orient_coeffs[2], orient_coeffs[3],
                                         orient_coeffs[4], orient_coeffs[5],
                                         exp_buf.raw_buffer(),
                                         tone_buf.raw_buffer(),
                                         gamma_buf.raw_buffer(),
                                         cw_buf.raw_buffer(),
                                         c2r_buf.raw_buffer(),
                                         r2f_buf.raw_buffer(),
                                         hs_table_buf.raw_buffer(),
                                         hs_encode_buf.raw_buffer(),
                                         hs_decode_buf.raw_buffer(),
                                         params.huesat_hue_div,
                                         params.huesat_sat_div,
                                         params.huesat_val_div,
                                         params.huesat_has_table,
                                         params.huesat_has_encoding,
                                         look_table_buf.raw_buffer(),
                                         look_encode_buf.raw_buffer(),
                                         look_decode_buf.raw_buffer(),
                                         params.look_hue_div,
                                         params.look_sat_div,
                                         params.look_val_div,
                                         params.look_has_table,
                                         params.look_has_encoding,
                                         mosaic_width, mosaic_height, out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
                                         stage4_y_plane,
                                         stage4_cb_plane,
                                         stage4_cr_plane)
        : (yuv420_output && fused_linear_rgb_source)
        ? raw_linear_rgb_fused_render_yuv420(
              stage4_src,
              fused_linear_black_buf.raw_buffer(),
              fused_linear_rgb_source->inv_range,
              fused_linear_rgb_source->src_row_stride_elements,
              crop_l, crop_t, src_w, src_h,
              src_scale,
              orient_coeffs[0], orient_coeffs[1],
              orient_coeffs[2], orient_coeffs[3],
              orient_coeffs[4], orient_coeffs[5],
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
              stage4_y_plane,
              stage4_cb_plane,
              stage4_cr_plane)
        : (yuv420_output && fused_mosaic_source)
        ? raw_bayer_fused_render_yuv420(stage4_src,
                                        fused_mosaic_source->red_x,
                                        fused_mosaic_source->red_y,
                                        fused_black_buf.raw_buffer(),
                                        fused_mosaic_source->inv_range,
                                        crop_l, crop_t, src_w, src_h,
                                        src_scale,
                                        orient_coeffs[0], orient_coeffs[1],
                                        orient_coeffs[2], orient_coeffs[3],
                                        orient_coeffs[4], orient_coeffs[5],
                                        exp_buf.raw_buffer(),
                                        tone_buf.raw_buffer(),
                                        gamma_buf.raw_buffer(),
                                        cw_buf.raw_buffer(),
                                        c2r_buf.raw_buffer(),
                                        r2f_buf.raw_buffer(),
                                        hs_table_buf.raw_buffer(),
                                        hs_encode_buf.raw_buffer(),
                                        hs_decode_buf.raw_buffer(),
                                        params.huesat_hue_div,
                                        params.huesat_sat_div,
                                        params.huesat_val_div,
                                        params.huesat_has_table,
                                        params.huesat_has_encoding,
                                        look_table_buf.raw_buffer(),
                                        look_encode_buf.raw_buffer(),
                                        look_decode_buf.raw_buffer(),
                                        params.look_hue_div,
                                        params.look_sat_div,
                                        params.look_val_div,
                                        params.look_has_table,
                                        params.look_has_encoding,
                                        mosaic_width, mosaic_height, out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
                                        stage4_y_plane,
                                        stage4_cb_plane,
                                        stage4_cr_plane)
        // Scaled AND yuv420. Ordered BEFORE the unscaled yuv420 arm for the
        // same reason the fused-and-yuv420 arm precedes it: the more specific
        // selector must win. Its argument list is
        // dng_render_stage4_scaled_preavg's verbatim — including dst_w/dst_h in
        // the same position, so the box geometry stays on the UNORIENTED scaled
        // extent — with the single RGBA8 destination replaced by the three
        // planes, exactly as the yuv420 arm below replaces dng_render_stage4's.
        // src_buf has already been cropped to the SOURCE extent by the `scaled`
        // branch of the crop block above, shared with the RGBA8 sized path.
        : (yuv420_output && scaled)
        ? stage4_scaled_yuv420_entry(
                                   stage4_src,
                                   src_scale,
                                   orient_coeffs[0], orient_coeffs[1],
                                   orient_coeffs[2], orient_coeffs[3],
                                   orient_coeffs[4], orient_coeffs[5],
                                   dst_w,
                                   dst_h,
                                   exp_buf.raw_buffer(),
                                   tone_buf.raw_buffer(),
                                   gamma_buf.raw_buffer(),
                                   cw_buf.raw_buffer(),
                                   c2r_buf.raw_buffer(),
                                   r2f_buf.raw_buffer(),
                                   hs_table_buf.raw_buffer(),
                                   hs_encode_buf.raw_buffer(),
                                   hs_decode_buf.raw_buffer(),
                                   params.huesat_hue_div,
                                   params.huesat_sat_div,
                                   params.huesat_val_div,
                                   params.huesat_has_table,
                                   params.huesat_has_encoding,
                                   look_table_buf.raw_buffer(),
                                   look_encode_buf.raw_buffer(),
                                   look_decode_buf.raw_buffer(),
                                   params.look_hue_div,
                                   params.look_sat_div,
                                   params.look_val_div,
                                   params.look_has_table,
                                   params.look_has_encoding,
                                   crop_l, crop_t, src_w, src_h, out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
                                   stage4_y_plane,
                                   stage4_cb_plane,
                                   stage4_cr_plane)
        : yuv420_output
        ? stage4_yuv420_entry(stage4_src,
                                   src_scale,
                                   orient_coeffs[0], orient_coeffs[1],
                                   orient_coeffs[2], orient_coeffs[3],
                                   orient_coeffs[4], orient_coeffs[5],
                                   exp_buf.raw_buffer(),
                                   tone_buf.raw_buffer(),
                                   gamma_buf.raw_buffer(),
                                   cw_buf.raw_buffer(),
                                   c2r_buf.raw_buffer(),
                                   r2f_buf.raw_buffer(),
                                   hs_table_buf.raw_buffer(),
                                   hs_encode_buf.raw_buffer(),
                                   hs_decode_buf.raw_buffer(),
                                   params.huesat_hue_div,
                                   params.huesat_sat_div,
                                   params.huesat_val_div,
                                   params.huesat_has_table,
                                   params.huesat_has_encoding,
                                   look_table_buf.raw_buffer(),
                                   look_encode_buf.raw_buffer(),
                                   look_decode_buf.raw_buffer(),
                                   params.look_hue_div,
                                   params.look_sat_div,
                                   params.look_val_div,
                                   params.look_has_table,
                                   params.look_has_encoding,
                                   crop_l, crop_t, src_w, src_h, out_w_oriented, out_h_oriented, stage4_tile_x0, stage4_tile_y0,
                                   stage4_y_plane,
                                   stage4_cb_plane,
                                   stage4_cr_plane)
        : fused_xtrans
        ? raw_xtrans_fused_render(stage4_src,
                                  fused_cfa_buf.raw_buffer(),
                                  fused_black_buf.raw_buffer(),
                                  fused_mosaic_source->inv_range,
                                  crop_l, crop_t, src_w, src_h,
                                  src_scale,
                                  orient_coeffs[0], orient_coeffs[1],
                                  orient_coeffs[2], orient_coeffs[3],
                                  orient_coeffs[4], orient_coeffs[5],
                                  exp_buf.raw_buffer(),
                                  tone_buf.raw_buffer(),
                                  gamma_buf.raw_buffer(),
                                  cw_buf.raw_buffer(),
                                  c2r_buf.raw_buffer(),
                                  r2f_buf.raw_buffer(),
                                  hs_table_buf.raw_buffer(),
                                  hs_encode_buf.raw_buffer(),
                                  hs_decode_buf.raw_buffer(),
                                  params.huesat_hue_div,
                                  params.huesat_sat_div,
                                  params.huesat_val_div,
                                  params.huesat_has_table,
                                  params.huesat_has_encoding,
                                  look_table_buf.raw_buffer(),
                                  look_encode_buf.raw_buffer(),
                                  look_decode_buf.raw_buffer(),
                                  params.look_hue_div,
                                  params.look_sat_div,
                                  params.look_val_div,
                                  params.look_has_table,
                                  params.look_has_encoding,
                                  output_blue_first, mosaic_width, mosaic_height, stage4_rgba)
        : fused_linear_rgb_source
        ? raw_linear_rgb_fused_render(
              stage4_src,
              fused_linear_black_buf.raw_buffer(),
              fused_linear_rgb_source->inv_range,
              fused_linear_rgb_source->src_row_stride_elements,
              crop_l, crop_t, src_w, src_h,
              src_scale,
              orient_coeffs[0], orient_coeffs[1],
              orient_coeffs[2], orient_coeffs[3],
              orient_coeffs[4], orient_coeffs[5],
              exp_buf.raw_buffer(),
              tone_buf.raw_buffer(),
              gamma_buf.raw_buffer(),
              cw_buf.raw_buffer(),
              c2r_buf.raw_buffer(),
              r2f_buf.raw_buffer(),
              hs_table_buf.raw_buffer(),
              hs_encode_buf.raw_buffer(),
              hs_decode_buf.raw_buffer(),
              params.huesat_hue_div,
              params.huesat_sat_div,
              params.huesat_val_div,
              params.huesat_has_table,
              params.huesat_has_encoding,
              look_table_buf.raw_buffer(),
              look_encode_buf.raw_buffer(),
              look_decode_buf.raw_buffer(),
              params.look_hue_div,
              params.look_sat_div,
              params.look_val_div,
              params.look_has_table,
              params.look_has_encoding,
              output_blue_first, stage4_rgba)
        : fused_mosaic_source
        ? raw_bayer_fused_render(stage4_src,
                                         fused_mosaic_source->red_x,
                                         fused_mosaic_source->red_y,
                                         fused_black_buf.raw_buffer(),
                                         fused_mosaic_source->inv_range,
                                         crop_l, crop_t, src_w, src_h,
                                         src_scale,
                                         // Six affine coefficients
                                         // immediately after src_scale, same
                                         // order and meaning as below.
                                         orient_coeffs[0], orient_coeffs[1],
                                         orient_coeffs[2], orient_coeffs[3],
                                         orient_coeffs[4], orient_coeffs[5],
                                         exp_buf.raw_buffer(),
                                         tone_buf.raw_buffer(),
                                         gamma_buf.raw_buffer(),
                                         cw_buf.raw_buffer(),
                                         c2r_buf.raw_buffer(),
                                         r2f_buf.raw_buffer(),
                                         hs_table_buf.raw_buffer(),
                                         hs_encode_buf.raw_buffer(),
                                         hs_decode_buf.raw_buffer(),
                                         params.huesat_hue_div,
                                         params.huesat_sat_div,
                                         params.huesat_val_div,
                                         params.huesat_has_table,
                                         params.huesat_has_encoding,
                                         look_table_buf.raw_buffer(),
                                         look_encode_buf.raw_buffer(),
                                         look_decode_buf.raw_buffer(),
                                         params.look_hue_div,
                                         params.look_sat_div,
                                         params.look_val_div,
                                         params.look_has_table,
                                         params.look_has_encoding,
                                         output_blue_first, mosaic_width, mosaic_height, stage4_rgba)
        : scaled
        ? stage4_scaled_entry(stage4_src,
                                         src_scale,
                                         // Six affine coefficients
                                         // immediately after src_scale.
                                         orient_coeffs[0], orient_coeffs[1],
                                         orient_coeffs[2], orient_coeffs[3],
                                         orient_coeffs[4], orient_coeffs[5],
                                         // Box geometry stays on the UNORIENTED
                                         // scaled extent (plan section 1.2: the
                                         // permutation is applied at the store).
                                         dst_w,
                                         dst_h,
                                         exp_buf.raw_buffer(),
                                         tone_buf.raw_buffer(),
                                         gamma_buf.raw_buffer(),
                                         cw_buf.raw_buffer(),
                                         c2r_buf.raw_buffer(),
                                         r2f_buf.raw_buffer(),
                                         hs_table_buf.raw_buffer(),
                                         hs_encode_buf.raw_buffer(),
                                         hs_decode_buf.raw_buffer(),
                                         params.huesat_hue_div,
                                         params.huesat_sat_div,
                                         params.huesat_val_div,
                                         params.huesat_has_table,
                                         params.huesat_has_encoding,
                                         look_table_buf.raw_buffer(),
                                         look_encode_buf.raw_buffer(),
                                         look_decode_buf.raw_buffer(),
                                         params.look_hue_div,
                                         params.look_sat_div,
                                         params.look_val_div,
                                         params.look_has_table,
                                         params.look_has_encoding,
                                         output_blue_first, crop_l, crop_t, src_w, src_h, stage4_rgba)
        : stage4_entry(stage4_src,
                                         src_scale,
                                         // Six affine coefficients
                                         // immediately after src_scale.
                                         orient_coeffs[0], orient_coeffs[1],
                                         orient_coeffs[2], orient_coeffs[3],
                                         orient_coeffs[4], orient_coeffs[5],
                                         exp_buf.raw_buffer(),
                                         tone_buf.raw_buffer(),
                                         gamma_buf.raw_buffer(),
                                         cw_buf.raw_buffer(),
                                         c2r_buf.raw_buffer(),
                                         r2f_buf.raw_buffer(),
                                         hs_table_buf.raw_buffer(),
                                         hs_encode_buf.raw_buffer(),
                                         hs_decode_buf.raw_buffer(),
                                         params.huesat_hue_div,
                                         params.huesat_sat_div,
                                         params.huesat_val_div,
                                         params.huesat_has_table,
                                         params.huesat_has_encoding,
                                         look_table_buf.raw_buffer(),
                                         look_encode_buf.raw_buffer(),
                                         look_decode_buf.raw_buffer(),
                                         params.look_hue_div,
                                         params.look_sat_div,
                                         params.look_val_div,
                                         params.look_has_table,
                                         params.look_has_encoding,
                                         output_blue_first, crop_l, crop_t, src_w, src_h, stage4_rgba);
    };
    // The kernel the chain above selects, for the segmentation log only.
    const char* const stage4_kernel_name =
        (yuv420_output && fused_exact_warp)
            ? (float_source ? "dng_bayer_warp_fused_render_yuv420_f32" : "dng_bayer_warp_fused_render_yuv420")
        : fused_exact_warp ? (float_source ? "dng_bayer_warp_fused_render_f32" : "dng_bayer_warp_fused_render")
        : (yuv420_output && fused_xtrans) ? "raw_xtrans_fused_render_yuv420"
        : (yuv420_output && fused_linear_rgb_source) ? "raw_linear_rgb_fused_render_yuv420"
        : (yuv420_output && fused_mosaic_source) ? "raw_bayer_fused_render_yuv420"
        : (yuv420_output && scaled) ? (float_source ? "dng_render_stage4_scaled_preavg_yuv420_f32" : "dng_render_stage4_scaled_preavg_yuv420")
        : yuv420_output ? (float_source ? "dng_render_stage4_yuv420_f32" : "dng_render_stage4_yuv420")
        : fused_xtrans ? "raw_xtrans_fused_render"
        : fused_linear_rgb_source ? "raw_linear_rgb_fused_render"
        : fused_mosaic_source ? "raw_bayer_fused_render"
        : scaled ? (float_source ? "dng_render_stage4_scaled_preavg_f32" : "dng_render_stage4_scaled_preavg")
        : float_source ? "dng_render_stage4_f32" : "dng_render_stage4";
    const int result = run_stage4_segmented(
        stage4_kernel_name, src_buf.raw_buffer(),
        fused_linear_rgb_source ? int64_t{fused_linear_rgb_source->src_row_stride_elements} : 0,
        stage4_kernel);
#endif
    // Test-only, disarmed in every production configuration.
    // Placed HERE — after the dispatch above has already committed a Metal
    // command buffer that writes the destination — because that is precisely
    // the window that hazard is about: a failure surfacing post-submission. Shadowing
    // `result` keeps the injection from touching the kernel call itself.
    const int injected_result =
        dngRenderStage4KernelFailureInjectionIsArmed()
            ? -32700  // arbitrary nonzero; the reason code reported is kKernel
            : result;
    if (pipelineVerbose()) {
        fprintf(stderr, "[Stage4-Diag] kernel=%s result=%d (runRenderStage4HalideAotFromDevice)\n",
                stage4_kernel_name, injected_result);
    }
    if (injected_result != 0) {
        // Plan section 1.6: the FFI layer reads this to report -403.
        g_stage4_failure_reason = Stage4FailureReason::kKernel;
        return false;
    }

    // Delivery, the same on every backend and in both formats:
    // Stage4Destination::deliver (wait, plus the device copy into the slot on
    // a discrete device). The device-to-host bracket covers the copies only,
    // never a bare wait.
    {
        const bool copies = destination.delivery_copies_to_caller();
        // Retire the kernel before the copy bracket opens, so the bracket
        // holds the copy only on every backend (Metal commits asynchronously;
        // Halide's Vulkan runtime already waits inside each dispatch).
        const int retire_rc = halide_device_sync(nullptr, destination.kernel_output());
        if (retire_rc != 0) {
            fprintf(stderr, "[Stage4] kernel retire failed rc=%d\n", retire_rc);
            g_stage4_failure_reason = Stage4FailureReason::kKernel;
            return false;
        }
        const double copy_t0 = nowMsForDeviceToHostCopyBracket();
        const int deliver_rc = destination.deliver();
        if (copies) {
            g_last_device_to_host_copy_ms = nowMsForDeviceToHostCopyBracket() - copy_t0;
        }
        if (deliver_rc != 0) {
            fprintf(stderr, "[Stage4] destination delivery failed rc=%d\n", deliver_rc);
            // Same class as a kernel failure — the FFI layer reports -403.
            g_stage4_failure_reason = Stage4FailureReason::kKernel;
            return false;
        }
    }

#if defined(DNG_STAGE4_SPLIT_KERNEL)
    // G1: src device allocation fully consumed — free it through the ORIGINAL
    // struct so the owner's halide_buffer_t sees device==0 and its Buffer
    // destructor (Bayer: the Stage3 device handle; LinearRaw: the device
    // Stage 2 chain; host step: the uploaded source) does not double-free a
    // stale handle. On a failure
    // return above the owner frees it.
    // I-D: a wrapped/arena-owned buffer must be detached, never device-freed —
    // halide_device_free on an arena-wrapped handle would free the arena's
    // region out from under the lane. The in-scope persistent_device_arena's
    // owns_buffer() inspects only this lane's own arena (a scan across every
    // lane would be a cross-lane data race); when the parameter is nullptr
    // (no arena on this lane) this reduces to a plain free.
    if (stage3_device_buf->device != 0 &&
        (persistent_device_arena == nullptr ||
         !persistent_device_arena->owns_buffer(stage3_device_buf))) {
        halide_device_free(nullptr, stage3_device_buf);
    }
    auto t3_fd = verbose_timing_fd ? std::chrono::high_resolution_clock::now()
                                   : std::chrono::high_resolution_clock::time_point{};
    // G1: both repack_src and d2h_src are ~0 (O(1) device-alias reshape, no
    // host round trip). The keys are kept so the [Stage4-Perf] parser and
    // baseline comparisons keep resolving.
    if (verbose_timing_fd) {
        fprintf(stderr, "[Stage4-Perf] FromDevice: repack_src=%.1f ms d2h_src=%.1f ms dispatch=%.1f ms copy_host=%.1f ms total=%.1f ms\n",
            std::chrono::duration<double, std::milli>(t1_fd - tcopy_fd).count(),
            std::chrono::duration<double, std::milli>(tcopy_fd - t0_fd).count(),
            std::chrono::duration<double, std::milli>(t2_fd - t1_fd).count(),
            std::chrono::duration<double, std::milli>(t3_fd - t2_fd).count(),
            std::chrono::duration<double, std::milli>(t3_fd - t0_fd).count());
    }
#endif

    return true;
}

// R2 sized decode: public accessor so dng_pipeline.cpp can size the Stage4
// output buffer by OUTPUT extent before the render runs. Same computation the
// render path itself uses — deliberately not duplicated there. Defined outside
// the anonymous namespace above so it has external linkage.
void dng_render_stage4_output_size(const dng_negative& negative,
                                   const dng_render& renderer,
                                   uint32_t& out_w,
                                   uint32_t& out_h) {
    const dng_point dst_size = computeOutputSize(negative, renderer);
    out_w = static_cast<uint32_t>(dst_size.h);
    out_h = static_cast<uint32_t>(dst_size.v);
}

bool dng_render_stage4_renders_unscaled(const dng_negative& negative,
                                        const dng_render& renderer) {
    // The extents render_stage4_halide_from_device_buffer dispatches with.
    const dng_point dst_size = computeOutputSize(negative, renderer);
    const dng_rect crop_area = negative.DefaultCropArea();
    return !stage4ExtentIsScaled(static_cast<int>(crop_area.W()), static_cast<int>(crop_area.H()),
                                 dst_size.h, dst_size.v);
}

// Stage4 prewarm at one size: one identity-parameter dispatch of the same
// from-device runner production uses, so the GPU pipeline state for that size
// is built before the first real decode. Same body on every backend.
void dng_render_stage4_prewarm_for_size(halide_buffer_t* source_device_buf,
                                        const FusedMosaicSource* fused_mosaic_source,
                                        int width, int height,
                                        uint8_t* dst_rgba_ptr,
                                        size_t dst_rgba_size) {
    if (source_device_buf == nullptr || width <= 0 || height <= 0 ||
        dst_rgba_ptr == nullptr ||
        dst_rgba_size < static_cast<size_t>(width) * static_cast<size_t>(height) * 4u) {
        return;
    }
    // Identity RenderParams through the same toIdentity*/ensureSafeHueSatMap
    // path buildRenderParams uses for the no-profile case. Values are
    // irrelevant (the output is discarded); only the buffer shapes matter.
    RenderParams params;
    toIdentityCurve(params.exp_ramp);
    toIdentityCurve(params.tone_curve);
    toIdentityCurve(params.encode_gamma);
    params.camera_white[0] = params.camera_white[1] = params.camera_white[2] = 1.0f;
    params.camera_to_rgb[0] = params.camera_to_rgb[4] = params.camera_to_rgb[8] = 1.0f;
    params.rgb_to_final[0] = params.rgb_to_final[4] = params.rgb_to_final[8] = 1.0f;
    toIdentityHueSatMap(params.huesat_table, params.huesat_hue_div,
                        params.huesat_sat_div, params.huesat_val_div,
                        params.huesat_has_table);
    toIdentityHueSatMap(params.look_table, params.look_hue_div,
                        params.look_sat_div, params.look_val_div,
                        params.look_has_table);
    toIdentityCurve(params.huesat_encode);
    toIdentityCurve(params.huesat_decode);
    toIdentityCurve(params.look_encode);
    toIdentityCurve(params.look_decode);
    ensureSafeHueSatMap(params.huesat_table, params.huesat_hue_div,
                        params.huesat_sat_div, params.huesat_val_div,
                        params.huesat_has_table);
    ensureSafeHueSatMap(params.look_table, params.look_hue_div,
                        params.look_sat_div, params.look_val_div,
                        params.look_has_table);
    (void)runRenderStage4HalideAotFromDevice(source_device_buf, 1.0f / 65535.0f,
                                             /*crop_l=*/0, /*crop_t=*/0,
                                             width, height, width, height,
                                             params, dst_rgba_ptr, /*ctx=*/nullptr,
                                             /*exif_orientation=*/1,
                                             /*persistent_device_arena=*/nullptr,
                                             fused_mosaic_source);
}

bool render_stage4_halide_from_device_buffer(dng_host& host,
                                              dng_negative& negative,
                                              const dng_render& renderer,
                                              halide_buffer_t* stage3_device_buf,
                                              float src_scale,
                                              const PipelineConfig& config,
                                              uint8_t* out_rgb_ptr,
                                              size_t out_rgb_size,
                                              uint32_t& out_w,
                                              uint32_t& out_h,
                                              int32_t exif_orientation,
                                              int32_t output_format,
                                              const Stage4DeviceFrameConsumer* device_frame_consumer,
                                              const FusedMosaicSource* fused_mosaic_source) {
    if (!stage3_device_buf) {
        return false;
    }

    // W6-2 / TD-20: shared dst_size helper.
    const dng_point dst_size = computeOutputSize(negative, renderer);
    out_w = static_cast<uint32_t>(dst_size.h);
    out_h = static_cast<uint32_t>(dst_size.v);

    // R2 sized decode: a size mismatch dispatches the scaled kernel.
    const dng_rect src_area = negative.DefaultCropArea();

    // The FORMAT's byte count, from the one sizing oracle every capacity
    // decision on this route uses (ceyx_output_format_size.h). Symmetric in w
    // and h, so the check holds for every orientation.
    const int64_t needed_signed = ceyx::output_format_byte_count(
        output_format, static_cast<int32_t>(out_w), static_cast<int32_t>(out_h));
    if (needed_signed < 0) {
        return false;
    }
    const size_t needed = static_cast<size_t>(needed_signed);
    if (device_frame_consumer != nullptr) {
        out_rgb_ptr = nullptr;  // the consumer is the destination
    } else if (out_rgb_size < needed || !out_rgb_ptr) {
        return false;
    }

    RenderParams params;
    if (!buildRenderParams(host, negative, renderer, config, params)) {
        return false;
    }

    const bool ok = runRenderStage4HalideAotFromDevice(
        stage3_device_buf, src_scale,
        static_cast<int>(src_area.l), static_cast<int>(src_area.t),
        static_cast<int>(src_area.W()), static_cast<int>(src_area.H()),
        static_cast<int>(out_w), static_cast<int>(out_h),
        params, out_rgb_ptr,
        dng_decode_context_for(host), exif_orientation,
        // The lane arena serves the destination region on a discrete device.
        ceyx::raw_persistent_device_arena_for_current_lane(),
        fused_mosaic_source, output_format,
        /*fused_linear_rgb_source=*/nullptr, device_frame_consumer);
    if (ok && ceyx_orientation_transposes_inline(exif_orientation)) {
        // Plan section 1.3: report the ORIENTED extent back to the caller.
        std::swap(out_w, out_h);
    }
    return ok;
}

bool render_stage4_halide_from_stage3_image(dng_host& host,
                                            dng_negative& negative,
                                            const dng_render& renderer,
                                            const PipelineConfig& config,
                                            uint8_t* out_rgb_ptr,
                                            size_t out_rgb_size,
                                            uint32_t& out_w,
                                            uint32_t& out_h,
                                            int32_t exif_orientation,
                                            int32_t output_format,
                                            const Stage4DeviceFrameConsumer* device_frame_consumer) {
    dng_image* stage3 = const_cast<dng_image*>(negative.Stage3Image());
    const halide_device_interface_t* device_interface = dng_halide_gpu_device_interface();
    // A uint16 Stage 3 (ranged) or the float32 Stage 3 of a float or uint32
    // DNG: the two storages dng_opcode_gpu_stage4_source_scale accepts.
    const bool float_stage3 = stage3 != nullptr && stage3->PixelType() == ttFloat;
    if (!stage3 || stage3->Planes() < 3 ||
        (!float_stage3 && (stage3->PixelType() != ttShort || stage3->PixelRange() == 0)) ||
        device_interface == nullptr) {
        return false;
    }

    // The whole Stage3 image, so DefaultCropArea offsets stay valid, goes
    // through the one host-to-device upload shared with the opcode chain.
    DngDeviceOpcodeChain upload_owner{DngDeviceImage{}};
    const DngDeviceImage source = dng_opcode_gpu_upload(*stage3, upload_owner);
    if (source.buf == nullptr) {
        fprintf(stderr, "[Stage4] Stage3 upload failed\n");
        return false;
    }
    return render_stage4_halide_from_device_buffer(
        host, negative, renderer, source.buf,
        dng_opcode_gpu_stage4_source_scale(source), config,
        out_rgb_ptr, out_rgb_size, out_w, out_h, exif_orientation, output_format,
        device_frame_consumer);
}
