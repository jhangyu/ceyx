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

// THE ONE READ-WIDTH CHOICE. A kernel binds every table either as 64-bit
// words or, on a target without 64-bit integers (Halide's Metal backend
// refuses them), as float32 elements over the SAME bytes: element 2w is the
// low half of word w and element 2w + 1 the high half (little-endian). The
// host packs identically for both; only the kernel's element type differs,
// and it is chosen here from the target's capability, nowhere else.
inline Halide::Type table_element_type(const Halide::Target& target) {
    return target.supports_type(Halide::UInt(64)) ? Halide::UInt(64) : Halide::Float(32);
}

// For a generator's configure(): table Inputs are declared without an
// element type (Input<Buffer<void, 1>>) and receive it here.
template <typename... PackedTables>
void set_table_element_types(const Halide::Target& target, PackedTables&... tables) {
    const Halide::Type type = table_element_type(target);
    (tables.set_type(type), ...);
}

template <typename PackedTable>
bool table_reads_words(const PackedTable& table) {
    return table.type() == Halide::UInt(64);
}

// Number of 64-bit words in a bound table.
template <typename PackedTable>
Halide::Expr table_word_count(const PackedTable& table) {
    return table_reads_words(table) ? table.dim(0).extent() : table.dim(0).extent() / 2;
}

// The two floats of word `word_index`: one 64-bit load, or two float loads.
template <typename PackedTable>
void read_table_word(const PackedTable& table, Halide::Expr word_index,
                     Halide::Expr& low, Halide::Expr& high) {
    if (table_reads_words(table)) {
        Halide::Expr word = table(word_index);
        low = Halide::reinterpret<float>(Halide::cast<uint32_t>(word));
        high = Halide::reinterpret<float>(Halide::cast<uint32_t>(word >> 32));
    } else {
        low = table(word_index * 2);
        high = table(word_index * 2 + 1);
    }
}

// Linear interpolation of a packed curve at v, v clamped to [0, 1].
template <typename PackedCurve>
Halide::Expr interpolate_packed_curve(const PackedCurve& curve, Halide::Expr v) {
    using Halide::cast;
    using Halide::clamp;
    Halide::Expr clamped = clamp(v, 0.0f, 1.0f);
    Halide::Expr max_index = table_word_count(curve) - 2;
    Halide::Expr position = clamped * cast<float>(max_index);
    Halide::Expr index = clamp(cast<int>(Halide::floor(position)), 0, max_index);
    Halide::Expr fraction = position - cast<float>(index);
    Halide::Expr first, second;
    read_table_word(curve, index, first, second);
    return first * (1.0f - fraction) + second * fraction;
}

// Number of nodes in a bound hue/saturation map.
template <typename PackedMap>
Halide::Expr hue_saturation_node_count(const PackedMap& map) {
    return table_word_count(map) / kWordsPerHueSaturationNode;
}

// Component of hue/saturation map node `node` (already clamped to the node
// range): 0 hue shift, 1 saturation scale, 2 value scale. Components 0 and 1
// read the same word, so a kernel reading both loads it once.
template <typename PackedMap>
Halide::Expr hue_saturation_node_component(const PackedMap& map, Halide::Expr node,
                                           int component) {
    Halide::Expr low, high;
    read_table_word(map, node * kWordsPerHueSaturationNode + (component == 2 ? 1 : 0),
                    low, high);
    return component == 1 ? high : low;
}

}  // namespace stage4_colour_table_layout
}  // namespace ceyx
#endif  // HALIDE_H

#endif  // CEYX_STAGE4_PACKED_COLOUR_TABLE_LAYOUT_H
