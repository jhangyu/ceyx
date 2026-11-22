// Host CFA interpolation table builder. Line-for-line port of the Adobe DNG
// SDK private builder in native/third_party/dng_sdk/source/dng_mosaic_info.cpp:
//   dng_bilinear_kernel::Add       (:76-114)
//   dng_bilinear_kernel::Finalize  (:118-238)
//   dng_bilinear_pattern::Calculate (:316-970), rectangular layout (case 1),
//   non-temp-scale branch, FullScale () == (1, 1).
// A wrong index here only shows as rare differ rows against the SDK Stage 3,
// so the SDK statement order, types and float arithmetic are kept literally
// (this file is compiled with -ffp-contract=off like the SDK, pipeline.cmake).
// SDK steps that are identity for layout 1 (the scale.v / scale.h == 2 delta
// adjustment in Finalize, the temp-scale branch, fOffset) are not ported; the
// layout check in the entries refuses every other layout.

#include "dng_cfa_interpolation_table.h"

#include <dng_mosaic_info.h>
#include <dng_point.h>
#include <dng_sdk_limits.h>
#include <dng_types.h>
#include <dng_utils.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>

namespace {

constexpr uint32 kMaximumKernelCount = DngCfaInterpolationTable::kMaximumTaps;
constexpr uint32 kMaximumPattern = DngCfaInterpolationTable::kMaximumPatternSize;
constexpr uint32 kRectangularLayout = 1;
constexpr int32_t kWeightTotal = 256;

static_assert(DngCfaInterpolationTable::kMaximumPatternSize == static_cast<int32_t>(kMaxCFAPattern),
              "table pattern limit must equal the SDK kMaxCFAPattern");

// SDK dng_bilinear_kernel. fOffset is not needed: the table stores deltas.
struct BilinearKernel {
    uint32 count = 0;
    dng_point delta[kMaximumKernelCount];
    real32 weight32[kMaximumKernelCount] = {};
    uint16 weight16[kMaximumKernelCount] = {};
    // The SDK only DNG_ASSERTs (debug builds) when a ninth entry arrives; the
    // table refuses the pattern instead of writing past the arrays.
    bool too_many_entries = false;

    void Add(const dng_point& add_delta, real32 weight) {
        // Don't add zero weight elements.
        if (weight <= 0.0f) {
            return;
        }
        // If the delta already matches an existing element, just combine the weights.
        for (uint32 j = 0; j < count; j++) {
            if (delta[j] == add_delta) {
                weight32[j] += weight;
                return;
            }
        }
        // Add element to list.
        if (count >= kMaximumKernelCount) {
            too_many_entries = true;
            return;
        }
        delta[count] = add_delta;
        weight32[count] = weight;
        count++;
    }

    void Finalize() {
        uint32 j;
        // Sort entries into row-column scan order.
        while (true) {
            bool did_swap = false;
            for (j = 1; j < count; j++) {
                dng_point& delta0 = delta[j - 1];
                dng_point& delta1 = delta[j];
                if (delta0.v > delta1.v || (delta0.v == delta1.v && delta0.h > delta1.h)) {
                    did_swap = true;
                    dng_point temp_delta = delta0;
                    delta0 = delta1;
                    delta1 = temp_delta;
                    real32 temp_weight = weight32[j - 1];
                    weight32[j - 1] = weight32[j];
                    weight32[j] = temp_weight;
                }
            }
            if (!did_swap) {
                break;
            }
        }
        // Calculate 16-bit weights.
        uint16 total = 0;
        uint32 biggest = 0;
        for (j = 0; j < count; j++) {
            // Round weights to 8 fractional bits (real32 * real64 -> Round_uint32 (real64), as the SDK).
            weight16[j] = (uint16)Round_uint32(weight32[j] * 256.0);
            // Keep track of total of weights.
            total += weight16[j];
            // Keep track of which weight is biggest.
            if (weight16[biggest] < weight16[j]) {
                biggest = j;
            }
        }
        // Adjust largest entry so total of weights is exactly 256.
        weight16[biggest] += (256 - total);
    }
};

// SDK dng_bilinear_pattern members used by Calculate.
struct BilinearPattern {
    uint32 pattern_rows = 0;
    uint32 pattern_columns = 0;
    BilinearKernel kernel[kMaximumPattern][kMaximumPattern];

    uint32 DeltaRow(uint32 row, int32 delta) { return (row + pattern_rows + delta) % pattern_rows; }

    uint32 DeltaColumn(uint32 column, int32 delta) { return (column + pattern_columns + delta) % pattern_columns; }

    static real32 LinearWeight1(int32 d1, int32 d2) {
        if (d1 == d2)
            return 1.0f;
        else
            return d2 / (real32)(d2 - d1);
    }

    static real32 LinearWeight2(int32 d1, int32 d2) {
        if (d1 == d2)
            return 0.0f;
        else
            return -d1 / (real32)(d2 - d1);
    }

    // dng_bilinear_pattern::Calculate, layout 1, scale (1, 1). The caller has
    // checked that plane_color occurs in the pattern (otherwise the SDK
    // double-bilinear searches below never terminate).
    void Calculate(uint32 rows, uint32 columns, const uint8 cfa_pattern[kMaximumPattern][kMaximumPattern],
                   uint8 plane_color) {
        uint32 j;
        uint32 k;
        uint32 pattern_row;
        uint32 pattern_column;

        pattern_rows = rows;
        pattern_columns = columns;

        // Find a boolean map for this plane color and layout (case 1: rectangular).
        bool map[kMaximumPattern][kMaximumPattern];
        for (j = 0; j < pattern_rows; j++) {
            for (k = 0; k < pattern_columns; k++) {
                map[j][k] = (cfa_pattern[j][k] == plane_color);
            }
        }

        // Find projections of maps.
        bool map_horizontal[kMaximumPattern];
        bool map_vertical[kMaximumPattern];
        for (j = 0; j < kMaximumPattern; j++) {
            map_horizontal[j] = false;
            map_vertical[j] = false;
        }
        for (j = 0; j < pattern_rows; j++) {
            for (k = 0; k < pattern_columns; k++) {
                if (map[j][k]) {
                    map_vertical[j] = true;
                    map_horizontal[k] = true;
                }
            }
        }

        // Find kernel for each pattern entry.
        for (pattern_row = 0; pattern_row < pattern_rows; pattern_row++) {
            for (pattern_column = 0; pattern_column < pattern_columns; pattern_column++) {
                BilinearKernel& entry = kernel[pattern_row][pattern_column];

                // Special case no interpolation case.
                if (map[pattern_row][pattern_column]) {
                    entry.Add(dng_point(0, 0), 1.0f);
                    continue;
                }

                // Special case common patterns in 3 by 3 neighborhood.
                uint32 n = DeltaRow(pattern_row, -1);
                uint32 s = DeltaRow(pattern_row, 1);
                uint32 w = DeltaColumn(pattern_column, -1);
                uint32 e = DeltaColumn(pattern_column, 1);

                bool map_north_west = map[n][w];
                bool map_north = map[n][pattern_column];
                bool map_north_east = map[n][e];

                bool map_west = map[pattern_row][w];
                bool map_east = map[pattern_row][e];

                bool map_south_west = map[s][w];
                bool map_south = map[s][pattern_column];
                bool map_south_east = map[s][e];

                // All sides. The SDK tests west twice and never east
                // (dng_mosaic_info.cpp:637); kept so the taps match the SDK.
                if (map_north && map_south && map_west && map_west) {
                    entry.Add(dng_point(-1, 0), 0.25f);
                    entry.Add(dng_point(0, -1), 0.25f);
                    entry.Add(dng_point(0, 1), 0.25f);
                    entry.Add(dng_point(1, 0), 0.25f);
                    continue;
                }

                // N & S.
                if (map_north && map_south) {
                    entry.Add(dng_point(-1, 0), 0.5f);
                    entry.Add(dng_point(1, 0), 0.5f);
                    continue;
                }

                // E & W.
                if (map_west && map_east) {
                    entry.Add(dng_point(0, -1), 0.5f);
                    entry.Add(dng_point(0, 1), 0.5f);
                    continue;
                }

                // N & SW & SE.
                if (map_north && map_south_west && map_south_east) {
                    entry.Add(dng_point(-1, 0), 0.50f);
                    entry.Add(dng_point(1, -1), 0.25f);
                    entry.Add(dng_point(1, 1), 0.25f);
                    continue;
                }

                // S & NW & NE.
                if (map_south && map_north_west && map_north_east) {
                    entry.Add(dng_point(-1, -1), 0.25f);
                    entry.Add(dng_point(-1, 1), 0.25f);
                    entry.Add(dng_point(1, 0), 0.50f);
                    continue;
                }

                // W & NE & SE.
                if (map_west && map_north_east && map_south_east) {
                    entry.Add(dng_point(-1, 1), 0.25f);
                    entry.Add(dng_point(0, -1), 0.50f);
                    entry.Add(dng_point(1, 1), 0.25f);
                    continue;
                }

                // E & NW & SW.
                if (map_east && map_north_west && map_south_west) {
                    entry.Add(dng_point(-1, -1), 0.25f);
                    entry.Add(dng_point(0, 1), 0.50f);
                    entry.Add(dng_point(1, -1), 0.25f);
                    continue;
                }

                // Four corners.
                if (map_north_west && map_north_east && map_south_east && map_south_west) {
                    entry.Add(dng_point(-1, -1), 0.25f);
                    entry.Add(dng_point(-1, 1), 0.25f);
                    entry.Add(dng_point(1, -1), 0.25f);
                    entry.Add(dng_point(1, 1), 0.25f);
                    continue;
                }

                // NW & SE
                if (map_north_west && map_south_east) {
                    entry.Add(dng_point(-1, -1), 0.50f);
                    entry.Add(dng_point(1, 1), 0.50f);
                    continue;
                }

                // NE & SW
                if (map_north_east && map_south_west) {
                    entry.Add(dng_point(-1, 1), 0.50f);
                    entry.Add(dng_point(1, -1), 0.50f);
                    continue;
                }

                // Else use double-bilinear kernel.
                int32 dv1 = 0;
                int32 dv2 = 0;

                while (!map_vertical[DeltaRow(pattern_row, dv1)]) {
                    dv1--;
                }

                while (!map_vertical[DeltaRow(pattern_row, dv2)]) {
                    dv2++;
                }

                real32 w1 = LinearWeight1(dv1, dv2) * 0.5f;
                real32 w2 = LinearWeight2(dv1, dv2) * 0.5f;

                int32 v1 = DeltaRow(pattern_row, dv1);
                int32 v2 = DeltaRow(pattern_row, dv2);

                int32 dh1 = 0;
                int32 dh2 = 0;

                while (!map[v1][DeltaColumn(pattern_column, dh1)]) {
                    dh1--;
                }

                while (!map[v1][DeltaColumn(pattern_column, dh2)]) {
                    dh2++;
                }

                entry.Add(dng_point(dv1, dh1), LinearWeight1(dh1, dh2) * w1);

                entry.Add(dng_point(dv1, dh2), LinearWeight2(dh1, dh2) * w1);

                dh1 = 0;
                dh2 = 0;

                while (!map[v2][DeltaColumn(pattern_column, dh1)]) {
                    dh1--;
                }

                while (!map[v2][DeltaColumn(pattern_column, dh2)]) {
                    dh2++;
                }

                entry.Add(dng_point(dv2, dh1), LinearWeight1(dh1, dh2) * w2);

                entry.Add(dng_point(dv2, dh2), LinearWeight2(dh1, dh2) * w2);

                dh1 = 0;
                dh2 = 0;

                while (!map_horizontal[DeltaColumn(pattern_column, dh1)]) {
                    dh1--;
                }

                while (!map_horizontal[DeltaColumn(pattern_column, dh2)]) {
                    dh2++;
                }

                w1 = LinearWeight1(dh1, dh2) * 0.5f;
                w2 = LinearWeight2(dh1, dh2) * 0.5f;

                int32 h1 = DeltaColumn(pattern_column, dh1);
                int32 h2 = DeltaColumn(pattern_column, dh2);

                dv1 = 0;
                dv2 = 0;

                while (!map[DeltaRow(pattern_row, dv1)][h1]) {
                    dv1--;
                }

                while (!map[DeltaRow(pattern_row, dv2)][h1]) {
                    dv2++;
                }

                entry.Add(dng_point(dv1, dh1), LinearWeight1(dv1, dv2) * w1);

                entry.Add(dng_point(dv2, dh1), LinearWeight2(dv1, dv2) * w1);

                dv1 = 0;
                dv2 = 0;

                while (!map[DeltaRow(pattern_row, dv1)][h2]) {
                    dv1--;
                }

                while (!map[DeltaRow(pattern_row, dv2)][h2]) {
                    dv2++;
                }

                entry.Add(dng_point(dv1, dh2), LinearWeight1(dv1, dv2) * w2);

                entry.Add(dng_point(dv2, dh2), LinearWeight2(dv1, dv2) * w2);
            }
        }

        // Non-temp scale case.
        for (pattern_row = 0; pattern_row < pattern_rows; pattern_row++) {
            for (pattern_column = 0; pattern_column < pattern_columns; pattern_column++) {
                kernel[pattern_row][pattern_column].Finalize();
            }
        }
    }
};

bool fail(std::string* error, const std::string& message) {
    if (error) {
        *error = message;
    }
    return false;
}

// Shared body of both entries. cfa_pattern holds SDK colour codes; plane p
// interpolates the sites whose code equals plane_colors[p] (SDK fCFAPlaneColor).
bool build_table(uint32 rows, uint32 columns, const uint8 cfa_pattern[kMaximumPattern][kMaximumPattern],
                 const uint8* plane_colors, uint32 planes, DngCfaInterpolationTable& table, std::string* error) {
    table = DngCfaInterpolationTable{};
    if (planes != 3 && planes != 4) {
        std::ostringstream message;
        message << "CFA interpolation table: colour planes must be 3 or 4, got " << planes;
        return fail(error, message.str());
    }
    if (rows < 1 || rows > kMaximumPattern || columns < 1 || columns > kMaximumPattern) {
        std::ostringstream message;
        message << "CFA interpolation table: pattern size must be 1.." << kMaximumPattern << " x 1.."
                << kMaximumPattern << ", got " << rows << " rows x " << columns << " columns";
        return fail(error, message.str());
    }
    for (uint32 plane = 0; plane < planes; plane++) {
        bool present = false;
        for (uint32 row = 0; row < rows; row++) {
            for (uint32 column = 0; column < columns; column++) {
                present = present || cfa_pattern[row][column] == plane_colors[plane];
            }
        }
        if (!present) {
            std::ostringstream message;
            message << "CFA interpolation table: plane " << plane << " colour " << unsigned(plane_colors[plane])
                    << " must occur in the " << rows << "x" << columns << " pattern, found 0 sites";
            return fail(error, message.str());
        }
    }

    const int32_t phase_count = static_cast<int32_t>(rows * columns);
    const int32_t plane_count = static_cast<int32_t>(planes);
    table.pattern_rows = static_cast<int32_t>(rows);
    table.pattern_columns = static_cast<int32_t>(columns);
    table.planes = plane_count;
    table.counts.assign(static_cast<size_t>(phase_count * plane_count), 0);
    table.packed.assign(static_cast<size_t>(phase_count * plane_count * DngCfaInterpolationTable::kMaximumTaps *
                                            DngCfaInterpolationTable::kFieldsPerTap),
                        0);

    for (uint32 plane = 0; plane < planes; plane++) {
        // ponytail: BilinearPattern is ~5 KB, heap so the 8x8 kernels stay off small thread stacks.
        auto pattern = std::make_unique<BilinearPattern>();
        pattern->Calculate(rows, columns, cfa_pattern, plane_colors[plane]);
        for (uint32 row = 0; row < rows; row++) {
            for (uint32 column = 0; column < columns; column++) {
                const BilinearKernel& entry = pattern->kernel[row][column];
                if (entry.too_many_entries) {
                    std::ostringstream message;
                    message << "CFA interpolation table: at most " << kMaximumKernelCount
                            << " taps per site, got more for plane " << plane << " at pattern row " << row
                            << " column " << column;
                    return fail(error, message.str());
                }
                const int32_t slot = (static_cast<int32_t>(row * columns + column)) * plane_count +
                                     static_cast<int32_t>(plane);
                table.counts[static_cast<size_t>(slot)] = static_cast<int32_t>(entry.count);
                int32_t weight_sum = 0;
                for (uint32 tap = 0; tap < entry.count; tap++) {
                    const size_t base = (static_cast<size_t>(slot) * DngCfaInterpolationTable::kMaximumTaps + tap) *
                                        DngCfaInterpolationTable::kFieldsPerTap;
                    table.packed[base + 0] = entry.delta[tap].h;
                    table.packed[base + 1] = entry.delta[tap].v;
                    table.packed[base + 2] = entry.weight16[tap];
                    weight_sum += entry.weight16[tap];
                    table.reach = std::max(table.reach, std::max(std::abs(entry.delta[tap].h),
                                                                 std::abs(entry.delta[tap].v)));
                }
                if (weight_sum != kWeightTotal) {
                    std::ostringstream message;
                    message << "CFA interpolation table: weight16 sum must be " << kWeightTotal << ", got "
                            << weight_sum << " for plane " << plane << " at pattern row " << row << " column "
                            << column;
                    return fail(error, message.str());
                }
            }
        }
    }
    return true;
}

}  // namespace

bool dng_build_cfa_interpolation_table(const dng_mosaic_info& mosaic_info, DngCfaInterpolationTable& table,
                                       std::string* error) {
    table = DngCfaInterpolationTable{};
    if (mosaic_info.fCFALayout != kRectangularLayout) {
        std::ostringstream message;
        message << "CFA interpolation table: CFALayout must be " << kRectangularLayout << " (rectangular), got "
                << mosaic_info.fCFALayout;
        return fail(error, message.str());
    }
    return build_table(static_cast<uint32>(mosaic_info.fCFAPatternSize.v),
                       static_cast<uint32>(mosaic_info.fCFAPatternSize.h), mosaic_info.fCFAPattern,
                       mosaic_info.fCFAPlaneColor, mosaic_info.fColorPlanes, table, error);
}

bool dng_build_cfa_interpolation_table_from_pattern(int32_t pattern_rows, int32_t pattern_columns,
                                                    const uint8_t* plane_per_site, int32_t planes,
                                                    DngCfaInterpolationTable& table, std::string* error) {
    table = DngCfaInterpolationTable{};
    if (plane_per_site == nullptr) {
        return fail(error, "CFA interpolation table: plane_per_site must be non-null, got null");
    }
    if (planes != 3 && planes != 4) {
        std::ostringstream message;
        message << "CFA interpolation table: colour planes must be 3 or 4, got " << planes;
        return fail(error, message.str());
    }
    if (pattern_rows < 1 || pattern_rows > DngCfaInterpolationTable::kMaximumPatternSize || pattern_columns < 1 ||
        pattern_columns > DngCfaInterpolationTable::kMaximumPatternSize) {
        std::ostringstream message;
        message << "CFA interpolation table: pattern size must be 1.." << kMaximumPattern << " x 1.."
                << kMaximumPattern << ", got " << pattern_rows << " rows x " << pattern_columns << " columns";
        return fail(error, message.str());
    }
    uint8 cfa_pattern[kMaximumPattern][kMaximumPattern] = {};
    for (int32_t row = 0; row < pattern_rows; row++) {
        for (int32_t column = 0; column < pattern_columns; column++) {
            const uint8_t plane = plane_per_site[row * pattern_columns + column];
            if (plane >= planes) {
                std::ostringstream message;
                message << "CFA interpolation table: plane_per_site must be in [0, " << planes << "), got "
                        << unsigned(plane) << " at row " << row << " column " << column;
                return fail(error, message.str());
            }
            cfa_pattern[row][column] = plane;
        }
    }
    const uint8 plane_colors[DngCfaInterpolationTable::kMaximumPlanes] = {0, 1, 2, 3};
    return build_table(static_cast<uint32>(pattern_rows), static_cast<uint32>(pattern_columns), cfa_pattern,
                       plane_colors, static_cast<uint32>(planes), table, error);
}

bool dng_pack_cfa_kernel_taps(const DngCfaInterpolationTable& table, DngCfaKernelTaps& packed, std::string* error) {
    constexpr int32_t slots = DngCfaKernelTaps::kKernelSlots;
    constexpr int32_t words = DngCfaKernelTaps::kWordsPerTap;
    constexpr int32_t kCoordinateBias = 16;
    constexpr int32_t kCoordinateFieldMask = 31;
    constexpr int32_t kRowShift = 5;
    constexpr int32_t kWeightShift = 10;
    constexpr int32_t kLiveFlagShift = 19;
    constexpr int32_t kScalarPhases = 4;
    constexpr int32_t kScalarPlaneSlots = 4;
    packed = DngCfaKernelTaps{};
    const int32_t phases = table.pattern_rows * table.pattern_columns;
    const bool period_two = table.pattern_rows == 2 && table.pattern_columns == 2;
    packed.taps.assign(static_cast<size_t>(phases * table.planes * slots * words), 0);
    if (period_two) {
        packed.scalars.assign(DngCfaKernelTaps::kPeriodTwoScalars, 0);
        packed.window_fits = true;
    }
    const auto field_inside_reach = [&](int32_t field) {
        return field >= kCoordinateBias - DngCfaKernelTaps::kSharedWindowReach &&
               field <= kCoordinateBias + DngCfaKernelTaps::kSharedWindowReach;
    };
    for (int32_t phase = 0; phase < phases; phase++) {
        for (int32_t plane = 0; plane < table.planes; plane++) {
            const int32_t slot = phase * table.planes + plane;
            const int32_t count = table.counts[static_cast<size_t>(slot)];
            if (count > slots) {
                std::ostringstream message;
                message << "CFA kernel taps: at most " << slots << " taps per (phase, plane), got " << count
                        << " for plane " << plane << " at phase " << phase << " of the " << table.pattern_rows
                        << "x" << table.pattern_columns << " pattern";
                return fail(error, message.str());
            }
            for (int32_t tap = 0; tap < slots; tap++) {
                const size_t source = (static_cast<size_t>(slot) * DngCfaInterpolationTable::kMaximumTaps + tap) *
                                      DngCfaInterpolationTable::kFieldsPerTap;
                const int32_t weight16 = table.packed[source + 2];
                const int32_t word = (table.packed[source + 0] + kCoordinateBias) |
                                     ((table.packed[source + 1] + kCoordinateBias) << kRowShift) |
                                     (weight16 << kWeightShift);
                const size_t target = (static_cast<size_t>(slot) * slots + tap) * words;
                packed.taps[target] = word;
                // weight16 / 256 exactly, the real32 dng_bilinear_kernel::Finalize recomputes.
                const float weight = static_cast<float>(weight16) * (1.0f / 256.0f);
                std::memcpy(&packed.taps[target + 1], &weight, sizeof(weight));
                if (period_two) {
                    const int32_t live = tap < count ? 1 : 0;
                    packed.scalars[static_cast<size_t>((phase * kScalarPlaneSlots + plane) * slots + tap)] =
                        word | (live << kLiveFlagShift);
                    // Same predicate over the same words as the kernel's former in-generator test: all
                    // taps of the planes in use, live or not (an unused slot packs dx = dy = 0).
                    if (!field_inside_reach(word & kCoordinateFieldMask) ||
                        !field_inside_reach((word >> kRowShift) & kCoordinateFieldMask)) {
                        packed.window_fits = false;
                    }
                }
            }
        }
    }
    static_assert(kScalarPhases * kScalarPlaneSlots * slots == DngCfaKernelTaps::kPeriodTwoScalars,
                  "period-2 scalar count must equal phases x plane slots x taps");
    return true;
}

bool dng_cfa_interpolation_table_is_bayer(const DngCfaInterpolationTable& table) {
    // Bayer = the table the SDK builds for one of the four 2x2 three-colour
    // phases with plane 0 red and plane 1 on the diagonal pair: exactly the
    // inputs the fused Bayer arms (red_x / red_y) assume.
    static const uint8_t kBayerPhases[4][4] = {
        {0, 1, 1, 2},  // RGGB
        {1, 0, 2, 1},  // GRBG
        {1, 2, 0, 1},  // GBRG
        {2, 1, 1, 0},  // BGGR
    };
    if (table.pattern_rows != 2 || table.pattern_columns != 2 || table.planes != 3) {
        return false;
    }
    for (const auto& phase : kBayerPhases) {
        DngCfaInterpolationTable reference;
        if (!dng_build_cfa_interpolation_table_from_pattern(2, 2, phase, 3, reference, nullptr)) {
            continue;
        }
        if (reference.counts == table.counts && reference.packed == table.packed) {
            return true;
        }
    }
    return false;
}
