#ifndef DNG_BAD_PIXELS_LIST_CODES_H_
#define DNG_BAD_PIXELS_LIST_CODES_H_

// FixBadPixelsList: the tables and codes shared by the host wrapper
// (src/pipeline/dng_opcode_gpu_badpixels_list.cpp) and the kernel generator
// (generators/DngOpcodeBadPixelsListGenerator.cpp). No Halide include.
namespace dng_bad_pixels_list {

// Offset sets {row, column} of FixClusteredRect (dng_bad_pixels.cpp
// :1602-1684); the first three sets, four entries each, are
// FixClusteredPixel's (:1094-1115). {0, 0} ends a set.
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

// Code the host passes per bad pixel: (set) | (offset mask << 4). Set 0..7 =
// the winning offset set, mask bit e = entry e is IsPointValid.
constexpr int kCodeSetBits = 15;
constexpr int kCodeMaskShift = 4;
constexpr int kCodeIsolated = 14;    // point: FixIsolatedPixel
constexpr int kCodeUnrepaired = 15;  // rectangle pixel with no valid offset: kept

// Rectangle modes (ProcessArea :1862-1903).
constexpr int kModeSingleColumn = 0;
constexpr int kModeSingleRow = 1;
constexpr int kModeClustered = 2;

// Fields of one points entry: x, y, code.
constexpr int kPointFields = 3;
// Fields of one rectangle item: mode, overlap x, overlap y, overlap width,
// overlap height, plan base, rectangle x, rectangle y, rectangle width.
constexpr int kItemFields = 9;

// The rectangle pass reads and writes at most this far outside its SDK tile
// (kBadRectPadding, dng_bad_pixels.h:223).
constexpr int kRectanglePadding = 4;

}  // namespace dng_bad_pixels_list

#endif  // DNG_BAD_PIXELS_LIST_CODES_H_
