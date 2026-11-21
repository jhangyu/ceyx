// raw_auto_exposure.cpp - see raw_auto_exposure.h for the interface contract.
// No LibRaw/Halide/DNG SDK header included.
#include "raw_auto_exposure.h"

#include "process_environment.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

void setReason(RawAutoExposureResult& r, const char* msg) {
    std::snprintf(r.reason, sizeof(r.reason), "%s", msg);
}

}  // namespace

RawAutoExposureResult raw_auto_exposure_estimate(const uint16_t* samples,
                                                  uint32_t width, uint32_t height,
                                                  uint32_t row_pitch_samples,
                                                  uint32_t stride_x, uint32_t stride_y,
                                                  const float black[4], float white_level,
                                                  const float wb_gain[4],
                                                  const uint8_t* colour_of_site,
                                                  uint32_t pattern_w, uint32_t pattern_h,
                                                  RawRenderEvalFn render_eval,
                                                  void* render_eval_ctx,
                                                  float auto_bright_thr) {
    RawAutoExposureResult result;

    // Revision 2.1: pattern_w == 0 means interleaved components (Foveon/
    // linear RGB) -- pattern_h is reused to carry components_per_pixel in
    // that mode; colour_of_site is unused. Otherwise colour_of_site is a
    // pattern_w x pattern_h lookup table and must be present and valid.
    const bool interleaved = (pattern_w == 0);
    if (!interleaved) {
        if (colour_of_site == nullptr || pattern_w == 0 || pattern_h == 0) {
            result.status = RawAutoExposureStatus::kUnsupportedLayout;
            result.auto_ev = 0.0f;
            setReason(result, "colour_of_site missing for a patterned layout");
            return result;
        }
        const size_t table_len = static_cast<size_t>(pattern_w) * pattern_h;
        for (size_t i = 0; i < table_len; ++i) {
            if (colour_of_site[i] >= 3) {
                result.status = RawAutoExposureStatus::kUnsupportedLayout;
                result.auto_ev = 0.0f;
                setReason(result, "colour_of_site entry out of range (>= 3)");
                return result;
            }
        }
    } else if (pattern_h == 0) {
        result.status = RawAutoExposureStatus::kUnsupportedLayout;
        result.auto_ev = 0.0f;
        setReason(result, "components_per_pixel is zero in interleaved mode");
        return result;
    }
    const uint32_t components_per_pixel = pattern_h;  // only meaningful when interleaved

    const uint32_t sx = stride_x < 1 ? 1 : stride_x;
    const uint32_t sy = stride_y < 1 ? 1 : stride_y;

    // Sample count is decided from geometry alone, before touching the
    // buffer, so this guard is cheap and does not depend on black/white
    // being sane.
    const uint64_t num_x = (static_cast<uint64_t>(width) + sx - 1) / sx;
    const uint64_t num_y = (static_cast<uint64_t>(height) + sy - 1) / sy;
    const uint64_t num_sampled = num_x * num_y;
    if (num_sampled < 4096) {
        result.status = RawAutoExposureStatus::kInsufficientSamples;
        result.auto_ev = 0.0f;
        setReason(result, "fewer than 4096 sampled pixels");
        return result;
    }

    float max_black = black[0];
    for (int c = 1; c < 4; ++c) max_black = std::max(max_black, black[c]);

    // Revision 2.2: no render-chain callback -> kNoRenderEval, auto_ev = 0.
    // Checked before the (otherwise wasted) histogram scan and before the
    // white/black geometry guard -- a missing callback is a caller-config
    // error, not a frame-content one, and must never silently fall back to
    // the withdrawn raw-domain formula.
    if (render_eval == nullptr) {
        result.status = RawAutoExposureStatus::kNoRenderEval;
        result.auto_ev = 0.0f;
        setReason(result, "no render_eval callback supplied");
        return result;
    }

    if (!std::isfinite(white_level) || white_level <= max_black) {
        result.status = RawAutoExposureStatus::kDegenerateFrame;
        result.auto_ev = 0.0f;
        setReason(result, "white_level <= max(black) or non-finite");
        return result;
    }

    // Black-subtracted, white-normalised histogram values, kept PER COLOUR
    // CLASS (Revision 2.2's Behavior block, corrected by Revision 2.4): the
    // estimator needs the highlight triple h = (q_R, q_G, q_B) -- exactly the
    // triple Stage 4 receives -- not one pooled quantile, so a strongly
    // tinted frame cannot have its clipped channel averaged away by the other
    // two. Revision 2.4: NOT WB-scaled here. render_eval already folds white
    // balance through camera_to_rgb * diag(gain); scaling these bins too
    // would stack two WB architectures. wb_gain is accepted for signature
    // compatibility / diagnostics only and is unused in this computation.
    (void)wb_gain;
    const float thr = auto_bright_thr <= 0.0f ? 0.01f : auto_bright_thr;
    const double keep_fraction = 1.0 - static_cast<double>(thr);
    float h[3] = {0.0f, 0.0f, 0.0f};

    if (!interleaved) {
        // T-V3 (spec-cpu-levers.md §6.2, Branch H): exact integer histogram
        // over the raw uint16_t sample, replacing the store-then-nth_element
        // scan. On this arm every colour_of_site entry is validated < 3
        // (:46-52), so colour_class == ch and each class has ONE constant
        // black_ch = black[ch] and ONE constant denom = white_level - black_ch
        // with denom > 0 (guaranteed by the guard at :93-98). The map
        // raw -> max(0, (raw - black_ch)/denom) is therefore non-decreasing in
        // the raw sample, so it preserves order statistics including ties and
        // the clamped-to-zero plateau: the cumulative walk below selects the
        // same value std::nth_element placed at quantile_idx, and the single
        // surviving divide is the SAME expression on the SAME operands, so the
        // float is bit-identical, not merely close (§6.3). Bin count is fixed
        // 65536 unconditionally -- the index IS the sample, so nothing can be
        // out of range and no per-sample clamp/shift is reintroduced (§6.5).
        constexpr size_t kHistogramBins = 65536;
        // 3 x 65536 x uint32_t = 768 KB, a single per-call buffer zeroed at
        // entry (replaces ~9.1 MB of per-decode vector growth). Deliberately
        // NOT static/thread_local: up to 8 decode lanes call this
        // concurrently, and the spec does not authorise a reused buffer
        // without a thread-safety argument (§6.5).
        std::vector<uint32_t> counts(3 * kHistogramBins, 0u);
        uint64_t class_count[3] = {0, 0, 0};
        for (uint64_t row = 0; row < height; row += sy) {
            const uint16_t* row_ptr = samples + static_cast<size_t>(row) * row_pitch_samples;
            for (uint64_t col = 0; col < width; col += sx) {
                const uint32_t site_row = static_cast<uint32_t>(row) % pattern_h;
                const uint32_t site_col = static_cast<uint32_t>(col) % pattern_w;
                const uint32_t ch = colour_of_site[site_row * pattern_w + site_col];
                ++counts[static_cast<size_t>(ch) * kHistogramBins +
                         static_cast<size_t>(row_ptr[col])];
                ++class_count[ch];
            }
        }
        for (int c = 0; c < 3; ++c) {
            if (class_count[c] == 0) continue;  // a class this layout never emits
            // IDENTICAL expression to the vector path's quantile index, with
            // values[c].size() replaced by this class's sample count.
            const size_t quantile_idx = static_cast<size_t>(std::min<double>(
                static_cast<double>(class_count[c] - 1),
                std::max<double>(0.0, keep_fraction * static_cast<double>(class_count[c]))));
            const uint32_t* class_counts = counts.data() + static_cast<size_t>(c) * kHistogramBins;
            uint64_t cumulative = 0;
            size_t raw_k = kHistogramBins - 1;
            for (size_t bin = 0; bin < kHistogramBins; ++bin) {
                cumulative += class_counts[bin];
                if (cumulative > quantile_idx) { raw_k = bin; break; }
            }
            const float black_ch = black[c];
            const float denom = white_level - black_ch;
            float v = (static_cast<float>(raw_k) - black_ch) / denom;
            v = std::max(0.0f, v);
            h[c] = v;
        }
        if (const std::optional<std::string> trace =
                ceyx::process_environment_variable("CEYX_AE_HISTOGRAM_TRACE")) {
            if ((*trace)[0] == '1') {
                // Direct proof the histogram path ran, per §6.6 AC 6. Never
                // inferred from a timing change.
                std::fprintf(stderr,
                             "[CEYX_AE_HISTOGRAM] arm=cfa n0=%llu n1=%llu n2=%llu\n",
                             static_cast<unsigned long long>(class_count[0]),
                             static_cast<unsigned long long>(class_count[1]),
                             static_cast<unsigned long long>(class_count[2]));
            }
        }
    } else {
        // Interleaved arm (Foveon / linear RGB): exact integer histogram PER
        // CHANNEL, because black[] is per channel. With >= 4 components,
        // ch = 0 and ch = 3 fold into class 0 under DIFFERENT black[ch], so
        // one raw-indexed histogram per class cannot reproduce the order
        // statistic (§6.4). Each channel's map raw -> max(0, (raw - black_ch)
        // / denom_ch) is non-decreasing in the raw sample, so walking a
        // class's channel histograms as a merge in increasing mapped value
        // visits the class's values in sorted order: the walk selects the
        // value std::nth_element placed at quantile_idx, computed by the SAME
        // expression on the SAME operands, so it is bit-identical.
        constexpr size_t kHistogramBins = 65536;
        constexpr uint32_t kChannelCount = 4;  // black[]/wb_gain[] range
        std::vector<uint32_t> counts(kChannelCount * kHistogramBins, 0u);
        // col % components_per_pixel, advanced incrementally: col steps by
        // sx, so the component steps by sx % components_per_pixel and wraps
        // at most once per step.
        const uint32_t component_step = sx % components_per_pixel;
        for (uint64_t row = 0; row < height; row += sy) {
            const uint16_t* row_ptr = samples + static_cast<size_t>(row) * row_pitch_samples;
            uint32_t component = 0;
            for (uint64_t col = 0; col < width; col += sx) {
                const uint32_t ch = component < kChannelCount ? component : component % kChannelCount;
                ++counts[static_cast<size_t>(ch) * kHistogramBins +
                         static_cast<size_t>(row_ptr[col])];
                component += component_step;
                if (component >= components_per_pixel) component -= components_per_pixel;
            }
        }
        const auto mapped_value = [&](uint32_t ch, size_t bin) {
            const float black_ch = black[ch];
            const float denom = white_level - black_ch;
            float v = (static_cast<float>(bin) - black_ch) / denom;
            return std::max(0.0f, v);
        };
        uint64_t class_count[3] = {0, 0, 0};
        for (int c = 0; c < 3; ++c) {
            uint32_t class_channels[kChannelCount];
            uint32_t class_channel_count = 0;
            for (uint32_t ch = 0; ch < kChannelCount; ++ch) {
                if ((ch < 3 ? ch : (ch % 3)) != static_cast<uint32_t>(c)) continue;
                class_channels[class_channel_count++] = ch;
                const uint32_t* channel_counts = counts.data() + static_cast<size_t>(ch) * kHistogramBins;
                for (size_t bin = 0; bin < kHistogramBins; ++bin) class_count[c] += channel_counts[bin];
            }
            if (class_count[c] == 0) continue;  // a class this layout never emits
            // IDENTICAL expression to the former vector path's quantile index,
            // with values[c].size() replaced by this class's sample count.
            const size_t quantile_idx = static_cast<size_t>(std::min<double>(
                static_cast<double>(class_count[c] - 1),
                std::max<double>(0.0, keep_fraction * static_cast<double>(class_count[c]))));
            size_t next_bin[kChannelCount] = {0, 0, 0, 0};
            uint64_t cumulative = 0;
            for (;;) {
                // The channel whose next non-empty bin maps to the smallest value.
                uint32_t pick = kChannelCount;
                float pick_value = 0.0f;
                for (uint32_t k = 0; k < class_channel_count; ++k) {
                    const uint32_t ch = class_channels[k];
                    const uint32_t* channel_counts = counts.data() + static_cast<size_t>(ch) * kHistogramBins;
                    while (next_bin[k] < kHistogramBins && channel_counts[next_bin[k]] == 0) ++next_bin[k];
                    if (next_bin[k] == kHistogramBins) continue;
                    const float value = mapped_value(ch, next_bin[k]);
                    if (pick == kChannelCount || value < pick_value) {
                        pick = k;
                        pick_value = value;
                    }
                }
                // cumulative reaches class_count[c] > quantile_idx before every
                // channel is exhausted, so a pick always exists here.
                const uint32_t ch = class_channels[pick];
                cumulative += counts[static_cast<size_t>(ch) * kHistogramBins + next_bin[pick]];
                ++next_bin[pick];
                if (cumulative > quantile_idx) {
                    h[c] = pick_value;
                    break;
                }
            }
        }
        if (const std::optional<std::string> trace =
                ceyx::process_environment_variable("CEYX_AE_HISTOGRAM_TRACE")) {
            if ((*trace)[0] == '1') {
                std::fprintf(stderr,
                             "[CEYX_AE_HISTOGRAM] arm=interleaved n0=%llu n1=%llu n2=%llu\n",
                             static_cast<unsigned long long>(class_count[0]),
                             static_cast<unsigned long long>(class_count[1]),
                             static_cast<unsigned long long>(class_count[2]));
            }
        }
    }

    // clip_value stays the GREEN-class quantile for diagnostics (Revision
    // 2.2's Behavior block); it no longer determines auto_ev directly.
    const float clip_value = h[1];
    if (!std::isfinite(h[0]) || !std::isfinite(h[1]) || !std::isfinite(h[2]) ||
        (h[0] <= 0.0f && h[1] <= 0.0f && h[2] <= 0.0f)) {
        result.status = RawAutoExposureStatus::kDegenerateFrame;
        result.auto_ev = 0.0f;
        result.clip_value = std::isfinite(clip_value) ? clip_value : 0.0f;
        setReason(result, "highlight triple non-finite or all <= 0");
        return result;
    }

    result.clip_value = clip_value;
    result.status = RawAutoExposureStatus::kOk;

    // Bisection solve (Revision 2.2): find ev in [0, 2] such that
    // render_eval(ctx, h, ev) == 1.0. There is no closed form -- render_eval
    // samples a tone curve that itself depends on ev, so the dependency is
    // circular. 30 iterations on the ONE triple h, not an image.
    const float f_lo = render_eval(render_eval_ctx, h, 0.0f);
    if (!std::isfinite(f_lo)) {
        result.status = RawAutoExposureStatus::kDegenerateFrame;
        result.auto_ev = 0.0f;
        setReason(result, "render_eval returned non-finite at ev=0");
        return result;
    }
    if (f_lo >= 1.0f) {
        // Already at or above output white with no gain: the reported defect
        // is darkness, so a would-be-negative EV is clamped to 0, not applied
        // -- and that clamp is observable, not silent.
        result.auto_ev = 0.0f;
        setReason(result, "already at or above output white at ev=0; no gain applied");
        return result;
    }

    float lo = 0.0f, hi = 2.0f;
    const float f_hi = render_eval(render_eval_ctx, h, hi);
    if (!std::isfinite(f_hi)) {
        result.status = RawAutoExposureStatus::kDegenerateFrame;
        result.auto_ev = 0.0f;
        setReason(result, "render_eval returned non-finite at ev=2");
        return result;
    }
    if (f_hi < 1.0f) {
        // The render never reaches output white inside the [0, 2] ceiling:
        // clamp to the ceiling rather than extrapolate past the contract's
        // range.
        result.auto_ev = hi;
    } else {
        for (int i = 0; i < 30; ++i) {
            const float mid = 0.5f * (lo + hi);
            const float f_mid = render_eval(render_eval_ctx, h, mid);
            if (!std::isfinite(f_mid) || f_mid < 1.0f) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        result.auto_ev = 0.5f * (lo + hi);
    }

    // Guard: never let a non-finite value escape, whichever branch produced
    // auto_ev.
    if (!std::isfinite(result.auto_ev)) {
        result.status = RawAutoExposureStatus::kDegenerateFrame;
        result.auto_ev = 0.0f;
        setReason(result, "auto_ev non-finite after bisection");
    }

    return result;
}
