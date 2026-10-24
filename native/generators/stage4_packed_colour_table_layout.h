#ifndef CEYX_STAGE4_PACKED_COLOUR_TABLE_LAYOUT_H
#define CEYX_STAGE4_PACKED_COLOUR_TABLE_LAYOUT_H

// THE packed layout of the Stage-4 colour tables, for every Stage-4 kernel
// and for the host code that fills them. One definition: the host packer and
// every kernel expression include this header, so the two sides cannot drift.
//
// Every table is a 1-D buffer of 64-bit words. A word carries the IEEE-754
// bits of two float32 values: the first in the low 32 bits, the second in the
// high 32 bits. The floats are the parameters' own bits, unchanged, so every
// kernel computes exactly what it computed from the plain float tables.
//
// 1-D curves (exposure ramp, tone curve, encode gamma, and the encode/decode
// curves of the hue/saturation and look maps): word i holds entries i (low)
// and i + 1 (high), so one read returns both interpolation neighbours. A
// curve of n entries packs to n words; the high half of the last word is 0
// (interpolation never reads past entry n - 1, because its index stops at
// n - 2).
//
// Hue/saturation maps (hue/saturation table, look table): node e is two
// words, at 2e and 2e + 1: (hue shift | saturation scale) and
// (value scale | 0). A map of n nodes packs to 2n words. The parameters keep
// the maps component-planar: n hue shifts, then n saturation scales, then n
// value scales.
//
// The host part below needs only the C++ standard library. The kernel part
// needs Halide and is available when Halide.h is included before this header.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ceyx {
namespace stage4_colour_table_layout {

constexpr int kWordsPerHueSaturationNode = 2;

inline uint64_t float_bits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return static_cast<uint64_t>(bits);
}

inline float low_float(uint64_t word) {
    const uint32_t bits = static_cast<uint32_t>(word);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline float high_float(uint64_t word) {
    return low_float(word >> 32);
}

// A curve of `entry_count` floats -> `entry_count` words.
inline std::vector<uint64_t> pack_curve(const float* entries, size_t entry_count) {
    std::vector<uint64_t> words(entry_count);
    for (size_t entry = 0; entry < entry_count; ++entry) {
        const uint64_t next = entry + 1 < entry_count ? float_bits(entries[entry + 1]) : 0u;
        words[entry] = float_bits(entries[entry]) | (next << 32);
    }
    return words;
}

inline std::vector<uint64_t> pack_curve(const std::vector<float>& entries) {
    return pack_curve(entries.data(), entries.size());
}

// A component-planar map of 3 * node_count floats -> 2 * node_count words.
inline std::vector<uint64_t> pack_hue_saturation_map(const float* component_planar,
                                                     size_t node_count) {
    std::vector<uint64_t> words(node_count * kWordsPerHueSaturationNode);
    const float* hue_shifts = component_planar;
    const float* saturation_scales = component_planar + node_count;
    const float* value_scales = component_planar + 2 * node_count;
    for (size_t node = 0; node < node_count; ++node) {
        words[node * kWordsPerHueSaturationNode] =
            float_bits(hue_shifts[node]) | (float_bits(saturation_scales[node]) << 32);
        words[node * kWordsPerHueSaturationNode + 1] = float_bits(value_scales[node]);
    }
    return words;
}

inline std::vector<uint64_t> pack_hue_saturation_map(const std::vector<float>& component_planar) {
    return pack_hue_saturation_map(component_planar.data(), component_planar.size() / 3);
}

}  // namespace stage4_colour_table_layout
}  // namespace ceyx

#if defined(HALIDE_H)
namespace ceyx {
namespace stage4_colour_table_layout {

inline Halide::Expr packed_low_float(const Halide::Expr& word) {
    return Halide::reinterpret<float>(Halide::cast<uint32_t>(word));
}

inline Halide::Expr packed_high_float(const Halide::Expr& word) {
    return Halide::reinterpret<float>(Halide::cast<uint32_t>(word >> 32));
}

// Linear interpolation of a packed curve at v, v clamped to [0, 1].
template <typename PackedCurve>
Halide::Expr interpolate_packed_curve(const PackedCurve& curve, Halide::Expr v) {
    using Halide::cast;
    using Halide::clamp;
    Halide::Expr clamped = clamp(v, 0.0f, 1.0f);
    Halide::Expr max_index = curve.dim(0).extent() - 2;
    Halide::Expr position = clamped * cast<float>(max_index);
    Halide::Expr index = clamp(cast<int>(Halide::floor(position)), 0, max_index);
    Halide::Expr fraction = position - cast<float>(index);
    Halide::Expr pair = curve(index);
    return packed_low_float(pair) * (1.0f - fraction) + packed_high_float(pair) * fraction;
}

// Component of hue/saturation map node `node` (already clamped to the node
// range): 0 hue shift, 1 saturation scale, 2 value scale. Components 0 and 1
// read the same word, so a kernel reading both loads it once.
template <typename PackedMap>
Halide::Expr hue_saturation_node_component(const PackedMap& map, Halide::Expr node,
                                           int component) {
    Halide::Expr word =
        map(node * kWordsPerHueSaturationNode + (component == 2 ? 1 : 0));
    return component == 1 ? packed_high_float(word) : packed_low_float(word);
}

}  // namespace stage4_colour_table_layout
}  // namespace ceyx
#endif  // HALIDE_H

#endif  // CEYX_STAGE4_PACKED_COLOUR_TABLE_LAYOUT_H
