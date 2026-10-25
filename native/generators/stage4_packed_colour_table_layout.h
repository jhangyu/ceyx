#ifndef CEYX_STAGE4_PACKED_COLOUR_TABLE_LAYOUT_H
#define CEYX_STAGE4_PACKED_COLOUR_TABLE_LAYOUT_H

// THE packed layout of the Stage-4 colour tables, for every Stage-4 kernel
// and for the host code that fills them. One definition: the host packer and
// every kernel expression include this header, so the two sides cannot drift.
//
// Every table is a 1-D float32 buffer of pairs: pair p is elements 2p and
// 2p + 1. The floats are the parameters' own values, unchanged, so every
// kernel computes exactly what it computed from the plain float tables.
// Every kernel on every target reads a pair as two float32 loads. No kernel
// reads the tables as 64-bit integers: Halide lowers the 64-bit shift that
// splits such a word into an emulated 64-bit division on GPUs without native
// 64-bit integers (87 per pixel on the Adreno 750, which pushed one Stage-4
// dispatch past the driver's 2 s limit).
//
// 1-D curves (exposure ramp, tone curve, encode gamma, and the encode/decode
// curves of the hue/saturation and look maps): pair i holds entries i and
// i + 1, so one read returns both interpolation neighbours. A curve of n
// entries packs to n pairs; the second half of the last pair is 0
// (interpolation never reads past entry n - 1, because its index stops at
// n - 2).
//
// Hue/saturation maps (hue/saturation table, look table): node e is two
// pairs, at 2e and 2e + 1: (hue shift, saturation scale) and
// (value scale, 0). A map of n nodes packs to 2n pairs. The parameters keep
// the maps component-planar: n hue shifts, then n saturation scales, then n
// value scales.
//
// The host part below needs only the C++ standard library. The kernel part
// needs Halide and is available when Halide.h is included before this header.

#include <cstddef>
#include <vector>

namespace ceyx {
namespace stage4_colour_table_layout {

constexpr int kFloatsPerPair = 2;
constexpr int kPairsPerHueSaturationNode = 2;

// A curve of `entry_count` floats -> `entry_count` pairs.
inline std::vector<float> pack_curve(const float* entries, size_t entry_count) {
    std::vector<float> pairs(entry_count * kFloatsPerPair);
    for (size_t entry = 0; entry < entry_count; ++entry) {
        pairs[entry * kFloatsPerPair] = entries[entry];
        pairs[entry * kFloatsPerPair + 1] = entry + 1 < entry_count ? entries[entry + 1] : 0.0f;
    }
    return pairs;
}

inline std::vector<float> pack_curve(const std::vector<float>& entries) {
    return pack_curve(entries.data(), entries.size());
}

// A component-planar map of 3 * node_count floats -> 2 * node_count pairs.
inline std::vector<float> pack_hue_saturation_map(const float* component_planar,
                                                  size_t node_count) {
    std::vector<float> pairs(node_count * kPairsPerHueSaturationNode * kFloatsPerPair);
    const float* hue_shifts = component_planar;
    const float* saturation_scales = component_planar + node_count;
    const float* value_scales = component_planar + 2 * node_count;
    for (size_t node = 0; node < node_count; ++node) {
        float* node_pairs = pairs.data() + node * kPairsPerHueSaturationNode * kFloatsPerPair;
        node_pairs[0] = hue_shifts[node];
        node_pairs[1] = saturation_scales[node];
        node_pairs[2] = value_scales[node];
        node_pairs[3] = 0.0f;
    }
    return pairs;
}

inline std::vector<float> pack_hue_saturation_map(const std::vector<float>& component_planar) {
    return pack_hue_saturation_map(component_planar.data(), component_planar.size() / 3);
}

}  // namespace stage4_colour_table_layout
}  // namespace ceyx

#if defined(HALIDE_H)
namespace ceyx {
namespace stage4_colour_table_layout {

// Number of pairs in a bound table.
template <typename PackedTable>
Halide::Expr table_pair_count(const PackedTable& table) {
    return table.dim(0).extent() / kFloatsPerPair;
}

// The two floats of pair `pair_index`.
template <typename PackedTable>
void read_table_pair(const PackedTable& table, Halide::Expr pair_index,
                     Halide::Expr& first, Halide::Expr& second) {
    first = table(pair_index * kFloatsPerPair);
    second = table(pair_index * kFloatsPerPair + 1);
}

// Linear interpolation of a packed curve at v, v clamped to [0, 1].
template <typename PackedCurve>
Halide::Expr interpolate_packed_curve(const PackedCurve& curve, Halide::Expr v) {
    using Halide::cast;
    using Halide::clamp;
    Halide::Expr clamped = clamp(v, 0.0f, 1.0f);
    Halide::Expr max_index = table_pair_count(curve) - 2;
    Halide::Expr position = clamped * cast<float>(max_index);
    Halide::Expr index = clamp(cast<int>(Halide::floor(position)), 0, max_index);
    Halide::Expr fraction = position - cast<float>(index);
    Halide::Expr first, second;
    read_table_pair(curve, index, first, second);
    return first * (1.0f - fraction) + second * fraction;
}

// Number of nodes in a bound hue/saturation map.
template <typename PackedMap>
Halide::Expr hue_saturation_node_count(const PackedMap& map) {
    return table_pair_count(map) / kPairsPerHueSaturationNode;
}

// Component of hue/saturation map node `node` (already clamped to the node
// range): 0 hue shift, 1 saturation scale, 2 value scale. Components 0 and 1
// sit in the same pair.
template <typename PackedMap>
Halide::Expr hue_saturation_node_component(const PackedMap& map, Halide::Expr node,
                                           int component) {
    Halide::Expr first, second;
    read_table_pair(map, node * kPairsPerHueSaturationNode + (component == 2 ? 1 : 0),
                    first, second);
    return component == 1 ? second : first;
}

}  // namespace stage4_colour_table_layout
}  // namespace ceyx
#endif  // HALIDE_H

#endif  // CEYX_STAGE4_PACKED_COLOUR_TABLE_LAYOUT_H
