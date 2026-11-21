// GPU opcode kernels: FixBadPixelsList (SDK dng_bad_pixels.cpp,
// dng_opcode_FixBadPixelsList::ProcessArea and its Fix* methods). Single-plane
// 16-bit image, any opcode list. Integer only.
//
// The host (src/pipeline/dng_opcode_gpu_badpixels_list.cpp) evaluates every
// decision the SDK takes from the list alone (isolation, IsPointValid, the
// winning offset set) with the SDK's own methods and passes it as codes;
// the kernels evaluate only the pixel arithmetic.
//
// dng_opcode_bad_pixels_list_points: dst = src with every bad point replaced.
//   Each point value reads only the original image: FixClusteredPixel reads
//   only IsPointValid offsets (no listed point, no rectangle pixel, inside),
//   FixIsolatedPixel runs only with no other bad pixel within 2 and 2 inside.
// dng_opcode_bad_pixels_list_rects: the SDK rectangle pass of ONE SDK tile, in
//   SDK order, on a scratch copy of that tile's source buffer (the point-pass
//   image, edge 2x2 phase repeat, padded by 4). Serial on one GPU thread:
//   FixSingleRow writes p4 [4] without the column step (dng_bad_pixels.cpp
//   :1567, same in Adobe DNG SDK 1.7.1 :1515), i.e. to (row - 4, column + 4)
//   of the bad row, and later columns and rectangles of the same tile read
//   those writes; only SDK order and the SDK tile reproduce it.
#include <functional>

#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

namespace {

// Offset sets {row, column} of FixClusteredRect (dng_bad_pixels.cpp
// :1602-1684); the first three sets are FixClusteredPixel's (:1094-1115).
// {0, 0} ends a set.
constexpr int kOffsetSets = 8;
constexpr int kOffsetSetSize = 8;
constexpr int kOffsets[kOffsetSets][kOffsetSetSize][2] = {
    {{-1, 1}, {-1, -1}, {1, -1}, {1, 1}, {0, 0}, {0, 0}, {0, 0}, {0, 0}},
    {{-2, 0}, {2, 0}, {0, -2}, {0, 2}, {0, 0}, {0, 0}, {0, 0}, {0, 0}},
    {{-2, -2}, {-2, 2}, {2, -2}, {2, 2}, {0, 0}, {0, 0}, {0, 0}, {0, 0}},
    {{-1, -3}, {-3, -1}, {1, -3}, {3, -1}, {-1, 3}, {-3, 1}, {1, 3}, {3, 1}},
    {{-4, 0}, {4, 0}, {0, -4}, {0, 4}, {0, 0}, {0, 0}, {0, 0}, {0, 0}},
    {{-3, -3}, {-3, 3}, {3, -3}, {3, 3}, {0, 0}, {0, 0}, {0, 0}, {0, 0}},
    {{-2, -4}, {-4, -2}, {2, -4}, {4, -2}, {-2, 4}, {-4, 2}, {2, 4}, {4, 2}},
    {{-4, -4}, {-4, 4}, {4, -4}, {4, 4}, {0, 0}, {0, 0}, {0, 0}, {0, 0}}};
constexpr int kPointOffsetSets = 3;
constexpr int kPointOffsetSetSize = 4;

// Codes the host passes per bad pixel: (set) | (offset mask << 4). Set
// 0..7 = the winning offset set, mask bit e = entry e is IsPointValid.
constexpr int kCodeSetBits = 15;
constexpr int kCodeMaskShift = 4;
constexpr int kCodeIsolated = 14;    // point: FixIsolatedPixel
constexpr int kCodeUnrepaired = 15;  // rectangle pixel with no valid offset: kept

// Rectangle modes (ProcessArea :1862-1903).
constexpr int kModeSingleColumn = 0;
constexpr int kModeSingleRow = 1;
constexpr int kModeClustered = 2;

// The rectangle pass reads and writes at most this far outside its SDK tile
// (kBadRectPadding, dng_bad_pixels.h:223).
constexpr int kRectanglePadding = 4;

using Tap = std::function<Expr(int, int)>;  // (row, column) index -> int32 pixel

Expr absolute_difference(const Expr &a, const Expr &b) { return abs(a - b); }  // uint32

// Offset of `entry` in `set`; a set >= set_count reads set set_count - 1, so an
// unused select branch never reaches farther than the sets in use.
Expr offset_component(const Expr &set, int set_count, int entry, int component) {
    Expr value = kOffsets[set_count - 1][entry][component];
    for (int s = set_count - 2; s >= 0; --s) {
        value = select(set == s, kOffsets[s][entry][component], value);
    }
    return value;
}

// FixClusteredPixel (sets 0..2, 4 entries) / FixClusteredRect (sets 0..7):
// (total + count / 2) / count over the valid entries of the winning set.
// sample(row offset, column offset) is uint32.
Expr clustered_estimate(const Expr &code, int set_count, int set_size,
                        const std::function<Expr(Expr, Expr)> &sample) {
    const Expr set = code & kCodeSetBits;
    Expr total = cast<uint32_t>(0);
    Expr count = cast<uint32_t>(0);
    for (int entry = 0; entry < set_size; ++entry) {
        const Expr valid = ((code >> (kCodeMaskShift + entry)) & 1) == 1;
        const Expr value =
            sample(offset_component(set, set_count, entry, 0),
                   offset_component(set, set_count, entry, 1));
        total += select(valid, value, cast<uint32_t>(0));
        count += select(valid, cast<uint32_t>(1), cast<uint32_t>(0));
    }
    // The host passes only codes with count >= 1; Halide defines x / 0 = 0.
    return (total + (count >> 1)) / count;
}

// Average of the estimates whose gradient is within (minimum * 3) >> 1 (both
// FixIsolatedPixel :1040-1075 and FixSingleColumn :1531-1567).
Expr gradient_weighted_estimate(const std::vector<Expr> &estimates,
                                const std::vector<Expr> &gradients) {
    Expr minimum = gradients[0];
    for (size_t i = 1; i < gradients.size(); ++i) minimum = min(minimum, gradients[i]);
    const Expr limit = (minimum * 3) >> 1;
    Expr total = cast<uint32_t>(0);
    Expr count = cast<uint32_t>(0);
    for (size_t i = 0; i < gradients.size(); ++i) {
        total += select(gradients[i] <= limit, estimates[i], cast<uint32_t>(0));
        count += select(gradients[i] <= limit, cast<uint32_t>(2), cast<uint32_t>(0));
    }
    return (total + (count >> 1)) / count;
}

Expr u32(const Expr &e) { return cast<uint32_t>(e); }

// FixIsolatedPixel (:863-1075). t(R, C) = pixel at (row - 2 + R, col - 2 + C).
Expr isolated_estimate(const Tap &t, const Expr &green) {
    std::vector<Expr> green_estimates, green_gradients, other_estimates, other_gradients;
    {
        // g00 b01 g02 b03 g04 / r10 g11 r12 g13 r14 / g20 b21 g22 b23 g24 /
        // r30 g31 r32 g33 r34 / g40 b41 g42 b43 g44
        const Expr b01 = t(0, 1), g02 = t(0, 2), b03 = t(0, 3);
        const Expr r10 = t(1, 0), g11 = t(1, 1), r12 = t(1, 2), g13 = t(1, 3), r14 = t(1, 4);
        const Expr g20 = t(2, 0), b21 = t(2, 1), b23 = t(2, 3), g24 = t(2, 4);
        const Expr r30 = t(3, 0), g31 = t(3, 1), r32 = t(3, 2), g33 = t(3, 3), r34 = t(3, 4);
        const Expr b41 = t(4, 1), g42 = t(4, 2), b43 = t(4, 3);
        auto d = absolute_difference;
        green_estimates = {u32(g02 + g42), u32(g11 + g33), u32(g20 + g24), u32(g13 + g31)};
        green_gradients = {
            d(g02, g42) + d(g11, g31) + d(g13, g33) + d(b01, b21) + d(b03, b23) + d(b21, b41) +
                d(b23, b43),
            d(g11, g33) + d(g02, g24) + d(g20, g42) + d(b01, b23) + d(r10, r32) + d(r12, r34) +
                d(b21, b43),
            d(g20, g24) + d(g11, g13) + d(g31, g33) + d(r10, r12) + d(r30, r32) + d(r12, r14) +
                d(r32, r34),
            d(g13, g31) + d(g02, g20) + d(g24, g42) + d(b03, b21) + d(r14, r32) + d(r12, r30) +
                d(b23, b41)};
    }
    {
        // b00 g01 b02 g03 b04 / g10 r11 g12 r13 g14 / b20 g21 b22 g23 b24 /
        // g30 r31 g32 r33 g34 / b40 g41 b42 g43 b44
        const Expr b00 = t(0, 0), g01 = t(0, 1), b02 = t(0, 2), g03 = t(0, 3), b04 = t(0, 4);
        const Expr g10 = t(1, 0), r11 = t(1, 1), g12 = t(1, 2), r13 = t(1, 3), g14 = t(1, 4);
        const Expr b20 = t(2, 0), g21 = t(2, 1), g23 = t(2, 3), b24 = t(2, 4);
        const Expr g30 = t(3, 0), r31 = t(3, 1), g32 = t(3, 2), r33 = t(3, 3), g34 = t(3, 4);
        const Expr b40 = t(4, 0), g41 = t(4, 1), b42 = t(4, 2), g43 = t(4, 3), b44 = t(4, 4);
        auto d = absolute_difference;
        other_estimates = {u32(b02 + b42), u32(b00 + b44), u32(b20 + b24), u32(b04 + b40)};
        other_gradients = {
            d(b02, b42) + d(g12, g32) + d(g01, g21) + d(g21, g41) + d(g03, g23) + d(g23, g43) +
                d(r11, r31) + d(r13, r33),
            d(b00, b44) + d(r11, r33) + d(g01, g23) + d(g10, g32) + d(g12, g34) + d(g21, g43) +
                d(b02, b24) + d(b20, b42),
            d(b20, b24) + d(g21, g23) + d(g10, g12) + d(g12, g14) + d(g30, g32) + d(g32, g34) +
                d(r11, r13) + d(r31, r33),
            d(b04, b40) + d(r13, r31) + d(g03, g21) + d(g14, g32) + d(g12, g30) + d(g23, g41) +
                d(b02, b20) + d(b24, b42)};
    }
    return select(green, gradient_weighted_estimate(green_estimates, green_gradients),
                  gradient_weighted_estimate(other_estimates, other_gradients));
}

// FixSingleColumn (:1183-1573) for one pixel. t(K, I) = the SDK's p<K> [I * cs]:
// row offset K - 4, column offset I - 4 of the column (FixSingleRow passes the
// transposed buffer). Returns Pin_uint32 (lower, estimate, upper).
Expr single_column_estimate(const Tap &t, const Expr &green) {
    auto d = absolute_difference;
    Expr green_value, other_value;
    {
        const Expr b03 = t(0, 3), b05 = t(0, 5);
        const Expr g11 = t(1, 1), g13 = t(1, 3), g15 = t(1, 5), g17 = t(1, 7);
        const Expr g22 = t(2, 2), b23 = t(2, 3), b25 = t(2, 5), g26 = t(2, 6);
        const Expr r30 = t(3, 0), g31 = t(3, 1), r32 = t(3, 2), g33 = t(3, 3), g35 = t(3, 5),
                   r36 = t(3, 6), g37 = t(3, 7), r38 = t(3, 8);
        const Expr g40 = t(4, 0), g42 = t(4, 2), b43 = t(4, 3), b45 = t(4, 5), g46 = t(4, 6),
                   g48 = t(4, 8);
        const Expr r50 = t(5, 0), g51 = t(5, 1), r52 = t(5, 2), g53 = t(5, 3), g55 = t(5, 5),
                   r56 = t(5, 6), g57 = t(5, 7), r58 = t(5, 8);
        const Expr g62 = t(6, 2), b63 = t(6, 3), b65 = t(6, 5), g66 = t(6, 6);
        const Expr g71 = t(7, 1), g73 = t(7, 3), g75 = t(7, 5), g77 = t(7, 7);
        const Expr b83 = t(8, 3), b85 = t(8, 5);

        // int32, arithmetic shift as the SDK's int32 >> 5.
        const Expr split = ((g22 + g62 + g26 + g66) * 4 + (g42 + g46) * 8 -
                            (g11 + g13 + g15 + g17) - (g31 + g33 + g35 + g37) * 3 -
                            (g51 + g53 + g55 + g57) * 3 - (g71 + g73 + g75 + g77) + 16) >>
                           5;
        const std::vector<Expr> estimates = {
            u32(g13 + g75 + split * 2), u32(g33 + g55 + split * 2), u32(g31 + g57 + split * 2),
            u32(g42 + g46),             u32(g37 + g51 + split * 2), u32(g35 + g53 + split * 2),
            u32(g15 + g73 + split * 2)};
        const std::vector<Expr> gradients = {
            d(g13, g75) + d(g15, g46) + d(g22, g53) + d(g35, g66) + d(g42, g73) + d(b03, b65) +
                d(b23, b85),
            d(g33, g55) + d(g22, g55) + d(g33, g66) + d(g13, g35) + d(g53, g75) + d(b23, b45) +
                d(b43, b65),
            d(g31, g57) + d(g33, g46) + d(g35, g48) + d(g40, g53) + d(g42, g55) + d(r30, r56) +
                d(r32, r58),
            d(g42, g46) * 2 + d(g33, g35) + d(g53, g55) + d(b23, b25) + d(b43, b45) +
                d(b63, b65),
            d(g37, g51) + d(g35, g42) + d(g33, g40) + d(g48, g55) + d(g46, g53) + d(r38, r52) +
                d(r36, r50),
            d(g35, g53) + d(g26, g53) + d(g35, g62) + d(g15, g33) + d(g55, g73) + d(b25, b43) +
                d(b45, b63),
            d(g15, g73) + d(g13, g42) + d(g26, g55) + d(g33, g62) + d(g46, g75) + d(b05, b63) +
                d(b25, b83)};
        // Min_uint32 of the (non-negative) greens; Pin_int32 (0, lower + split,
        // 65535) with the uint32 sum read back as int32.
        const Expr lower_greens = u32(min(min(g33, g35), min(g53, g55)));
        const Expr upper_greens = u32(max(max(g33, g35), max(g53, g55)));
        const Expr lower = u32(clamp(cast<int32_t>(lower_greens + u32(split)), 0, 65535));
        const Expr upper = u32(clamp(cast<int32_t>(upper_greens + u32(split)), 0, 65535));
        const Expr estimate = gradient_weighted_estimate(estimates, gradients);
        green_value = max(lower, min(estimate, upper));
    }
    {
        const Expr b02 = t(0, 2), g03 = t(0, 3), g05 = t(0, 5), b06 = t(0, 6);
        const Expr r13 = t(1, 3), r15 = t(1, 5);
        const Expr b20 = t(2, 0), b22 = t(2, 2), g23 = t(2, 3), g25 = t(2, 5), b26 = t(2, 6),
                   b28 = t(2, 8);
        const Expr r31 = t(3, 1), g32 = t(3, 2), r33 = t(3, 3), r35 = t(3, 5), g36 = t(3, 6),
                   r37 = t(3, 7);
        const Expr g41 = t(4, 1), b42 = t(4, 2), g43 = t(4, 3), g45 = t(4, 5), b46 = t(4, 6),
                   g47 = t(4, 7);
        const Expr r51 = t(5, 1), g52 = t(5, 2), r53 = t(5, 3), r55 = t(5, 5), g56 = t(5, 6),
                   r57 = t(5, 7);
        const Expr b60 = t(6, 0), b62 = t(6, 2), g63 = t(6, 3), g65 = t(6, 5), b66 = t(6, 6),
                   b68 = t(6, 8);
        const Expr r73 = t(7, 3), r75 = t(7, 5);
        const Expr b82 = t(8, 2), g83 = t(8, 3), g85 = t(8, 5), b86 = t(8, 6);

        const std::vector<Expr> estimates = {u32(b02 + b86), u32(b22 + b66), u32(b20 + b68),
                                             u32(b42 + b46), u32(b28 + b60), u32(b26 + b62),
                                             u32(b06 + b82)};
        const std::vector<Expr> gradients = {
            d(b02, b86) + d(r13, r55) + d(r33, r75) + d(g03, g45) + d(g23, g65) + d(g43, g85),
            d(b22, b66) + d(r13, r35) + d(r33, r55) + d(r53, r75) + d(g23, g45) + d(g43, g65),
            d(b20, b68) + d(r31, r55) + d(r33, r57) + d(g23, g47) + d(g32, g56) + d(g41, g65),
            // The SDK's literal Abs_int32 (g43 - g43) (:1475), always 0.
            d(b42, b46) + d(r33, r35) + d(r53, r55) + d(g32, g36) + d(g43, g43) + d(g52, g56),
            d(b28, b60) + d(r37, r53) + d(r35, r51) + d(g25, g41) + d(g36, g52) + d(g47, g63),
            d(b26, b62) + d(r15, r33) + d(r35, r53) + d(r55, r73) + d(g25, g43) + d(g45, g63),
            d(b06, b82) + d(r15, r53) + d(r35, r73) + d(g05, g43) + d(g25, g63) + d(g45, g83)};
        const Expr lower = u32(min(b42, b46));
        const Expr upper = u32(max(b42, b46));
        const Expr estimate = gradient_weighted_estimate(estimates, gradients);
        other_value = max(lower, min(estimate, upper));
    }
    return select(green, green_value, other_value);
}

}  // namespace

class DngOpcodeBadPixelsListPointsGenerator
    : public Generator<DngOpcodeBadPixelsListPointsGenerator> {
public:
    Input<Buffer<uint16_t, 2>> src{"src"};    // x, y; absolute coordinates (segment crops)
    Input<Buffer<int32_t, 2>> points{"points"};  // (field, point): x, y, code
    Input<int32_t> point_count{"point_count"};
    // The output tile of this dispatch: only points inside it are written.
    Input<int32_t> tile_x0{"tile_x0"};
    Input<int32_t> tile_y0{"tile_y0"};
    Input<int32_t> tile_x1{"tile_x1"};
    Input<int32_t> tile_y1{"tile_y1"};
    // A pixel is green when ((x + y + green_parity) & 1) == 0 (IsGreen).
    Input<int32_t> green_parity{"green_parity"};
    Input<int32_t> image_width{"image_width"};
    Input<int32_t> image_height{"image_height"};
    Output<Buffer<uint16_t, 2>> dst{"dst"};

    Var x{"x"}, y{"y"};
    RDom r;

    void generate() {
        src.dim(0).set_stride(1);
        dst.dim(0).set_stride(1);
        points.dim(0).set_bounds(0, 3);

        Internal::run_with_large_stack([&] {
            dst(x, y) = src(x, y);
            r = RDom(0, point_count, "r");
            const Expr point_x = points(0, r.x);
            const Expr point_y = points(1, r.x);
            const Expr code = points(2, r.x);
            r.where(point_x >= tile_x0 && point_x < tile_x1 && point_y >= tile_y0 &&
                    point_y < tile_y1);
            // The clamps never move a point (the where clause keeps it in the
            // tile); they give bounds inference the tile.
            const Expr px = clamp(point_x, tile_x0, tile_x1 - 1);
            const Expr py = clamp(point_y, tile_y0, tile_y1 - 1);
            // Every tap the SDK uses is inside the image; the edge repeat only
            // keeps the unused branch of each select inside the bound region.
            auto pixel = [&](const Expr &row_offset, const Expr &column_offset) {
                return src(map_repeat_coord(px + column_offset, image_width),
                           map_repeat_coord(py + row_offset, image_height));
            };
            const Tap isolated_tap = [&](int row, int column) {
                return cast<int32_t>(pixel(row - 2, column - 2));
            };
            const Expr green = ((px + py + green_parity) & 1) == 0;
            const Expr value =
                select((code & kCodeSetBits) == kCodeIsolated, isolated_estimate(isolated_tap, green),
                       clustered_estimate(code, kPointOffsetSets, kPointOffsetSetSize,
                                          [&](Expr row_offset, Expr column_offset) {
                           return cast<uint32_t>(pixel(row_offset, column_offset));
                       }));
            dst(px, py) = cast<uint16_t>(value);
        });
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
        RVar ro("ro"), ri("ri");
        if (get_target().has_gpu_feature()) {
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
            // Distinct points (the host drops duplicates) write distinct pixels.
            dst.update().allow_race_conditions().gpu_tile(r.x, ro, ri, 64,
                                                          TailStrategy::GuardWithIf);
        }
    }
};

class DngOpcodeBadPixelsListRectsGenerator
    : public Generator<DngOpcodeBadPixelsListRectsGenerator> {
public:
    Input<Buffer<uint16_t, 2>> src{"src"};      // the point-pass image, absolute coordinates
    // (field, item): mode, x0, y0, width, height (the rectangle & SDK tile),
    // plan base, plan x0, plan y0, plan width (clustered mode).
    Input<Buffer<int32_t, 2>> items{"items"};
    Input<Buffer<uint16_t, 1>> plans{"plans"};  // codes of clustered rectangle pixels
    Input<int32_t> item_begin{"item_begin"};
    Input<int32_t> item_count{"item_count"};
    Input<int32_t> max_area{"max_area"};        // largest width * height of the items
    // The SDK tile (dstArea), half-open.
    Input<int32_t> tile_x0{"tile_x0"};
    Input<int32_t> tile_y0{"tile_y0"};
    Input<int32_t> tile_x1{"tile_x1"};
    Input<int32_t> tile_y1{"tile_y1"};
    Input<int32_t> green_parity{"green_parity"};
    Input<int32_t> image_width{"image_width"};
    Input<int32_t> image_height{"image_height"};
    Output<Buffer<uint16_t, 2>> dst{"dst"};

    Var x{"x"}, y{"y"};
    Func scratch{"scratch"};

    void generate() {
        src.dim(0).set_stride(1);
        dst.dim(0).set_stride(1);
        items.dim(0).set_bounds(0, 9);

        Internal::run_with_large_stack([&] {
            // The SDK source buffer: Get (edge_repeat 2, 2), RepeatSubArea after
            // the point fixes (:1847-1853).
            scratch(x, y) = src(map_repeat_coord(x, image_width), map_repeat_coord(y, image_height));

            // Items in SDK order (rectangle list order); pixels row by row.
            RDom r(0, max_area, 0, item_count, "r");
            const Expr item = item_begin + r.y;
            const Expr mode = items(0, item);
            const Expr width = items(3, item);
            r.where(r.x < width * items(4, item));
            const Expr cx = items(1, item) + r.x % width;
            const Expr cy = items(2, item) + r.x / width;
            const Expr row_mode = mode == kModeSingleRow;
            // Every SDK access stays within kRectanglePadding of the tile; the
            // clamps never move one, they give bounds inference the region.
            auto in_x = [&](const Expr &e) {
                return clamp(e, tile_x0 - kRectanglePadding, tile_x1 - 1 + kRectanglePadding);
            };
            auto in_y = [&](const Expr &e) {
                return clamp(e, tile_y0 - kRectanglePadding, tile_y1 - 1 + kRectanglePadding);
            };
            const Tap column_tap = [&](int k, int i) {
                return cast<int32_t>(scratch(in_x(cx + select(row_mode, k - 4, i - 4)),
                                             in_y(cy + select(row_mode, i - 4, k - 4))));
            };
            const Expr green = ((cx + cy + green_parity) & 1) == 0;
            const Expr column_value = single_column_estimate(column_tap, green);

            // Non-clustered items carry no plan; the clamp keeps their unused
            // read inside the buffer.
            const Expr plan_index =
                items(5, item) + (cx - items(6, item)) + (cy - items(7, item)) * items(8, item);
            const Expr code = cast<int32_t>(plans(
                clamp(plan_index, plans.dim(0).min(), plans.dim(0).min() + plans.dim(0).extent() - 1)));
            const Expr kept = cast<uint32_t>(scratch(in_x(cx), in_y(cy)));
            const Expr clustered_value =
                select((code & kCodeSetBits) == kCodeUnrepaired, kept,
                       clustered_estimate(code, kOffsetSets, kOffsetSetSize,
                                          [&](Expr row_offset, Expr column_offset) {
                           return cast<uint32_t>(
                               scratch(in_x(cx + column_offset), in_y(cy + row_offset)));
                       }));
            const Expr value = select(mode == kModeClustered, clustered_value, column_value);
            // FixSingleRow's write lands at (row - 4, column + 4) (header note).
            scratch(in_x(cx + select(row_mode, 4, 0)), in_y(cy - select(row_mode, 4, 0))) =
                cast<uint16_t>(value);

            dst(x, y) = scratch(x, y);
        });
    }

    void schedule() {
        widen_boolean_kernel_arguments(get_pipeline());
        Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
        scratch.compute_root();
        if (get_target().has_gpu_feature()) {
            scratch.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
            scratch.update().gpu_single_thread();
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeBadPixelsListPointsGenerator, dng_opcode_bad_pixels_list_points)
HALIDE_REGISTER_GENERATOR(DngOpcodeBadPixelsListRectsGenerator, dng_opcode_bad_pixels_list_rects)
