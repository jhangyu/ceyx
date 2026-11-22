#ifndef DNG_CFA_INTERPOLATION_TABLE_H_
#define DNG_CFA_INTERPOLATION_TABLE_H_

// ---------------------------------------------------------------------------
// Host CFA interpolation table: the per-phase, per-plane bilinear taps of the
// Adobe DNG SDK demosaic, built by a line-for-line port of the SDK private
// builder (dng_mosaic_info.cpp: dng_bilinear_kernel::Add / Finalize and
// dng_bilinear_pattern::Calculate). One generic GPU demosaic kernel evaluates
// these taps, so it reproduces the SDK Stage 3 bit for bit for every
// rectangular CFA up to 8x8 with 3 or 4 colour planes (Bayer, 2x2 four-colour,
// X-Trans 6x6).
//
// Phase convention: phase_row = y mod pattern_rows, phase_column = x mod
// pattern_columns in Stage 2 image coordinates, as the SDK interpolator does
// (dng_mosaic_info.cpp `patPhase = dstCol % patCols`, `patRow = dstRow % patRows`).
// Per (phase, plane) the weight16 entries sum to 256. The float32 weight of a
// tap is weight16 * (1.0f / 256.0f), the value Finalize recomputes.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

class dng_mosaic_info;

struct DngCfaInterpolationTable {
  static constexpr int32_t kMaximumTaps = 8;          // SDK dng_bilinear_kernel::kMaxCount (dng_mosaic_info.cpp:41-44)
  static constexpr int32_t kMaximumPatternSize = 8;   // SDK kMaxCFAPattern (dng_sdk_limits.h:52)
  static constexpr int32_t kMaximumPlanes = 4;
  static constexpr int32_t kFieldsPerTap = 3;         // dx, dy, weight16
  int32_t pattern_rows = 0;
  int32_t pattern_columns = 0;
  int32_t planes = 0;          // 3 or 4
  int32_t reach = 0;           // max |dx|, |dy| over taps with index < count
  // counts[(phase_row * pattern_columns + phase_column) * planes + plane] = SDK fCounts after Finalize
  std::vector<int32_t> counts;
  // packed[(((phase_row * pattern_columns + phase_column) * planes + plane) * kMaximumTaps + tap) * kFieldsPerTap + field]
  // taps in SDK Finalize order (row-column scan order); slots with tap >= count are all zero.
  std::vector<int32_t> packed;
};

// The generic kernel's tap input: the table repacked to `kKernelSlots` taps per (phase, plane).
struct DngCfaKernelTaps {
  static constexpr int32_t kKernelSlots = 4;      // generator param `slots`
  static constexpr int32_t kWordsPerTap = 2;      // word 0 = packed tap, word 1 = float32 weight bits
  static constexpr int32_t kPeriodTwoScalars = 64;  // 4 phases x 4 plane slots x 4 taps
  // Largest |dx|, |dy| of a tap the period-2 shared-window path serves (the generator's kWindowReach).
  static constexpr int32_t kSharedWindowReach = 1;
  // taps[((phase * planes + plane) * kKernelSlots + tap) * kWordsPerTap + word]
  //   word 0 = (dx + 16) | (dy + 16) << 5 | weight16 << 10
  //   word 1 = bits of float32 (weight16 * (1.0f / 256.0f)), 0 for weight16 0 (the SDK Finalize real32)
  std::vector<int32_t> taps;
  // 2x2 patterns only (else empty): scalars[(phase * 4 + plane) * 4 + tap] = word 0 | (tap < count ? 1 : 0) << 19
  std::vector<int32_t> scalars;
  // 2x2 patterns only (else false): every scalar of the planes in use has |dx|, |dy| <= kSharedWindowReach;
  // the period-2 kernel's `window_fits` input.
  bool window_fits = false;
};

// false + *error (pattern size, plane, phase, count) when any count > kKernelSlots; never truncates.
bool dng_pack_cfa_kernel_taps(const DngCfaInterpolationTable& table, DngCfaKernelTaps& packed, std::string* error);

// Rectangular layout only (fCFALayout == 1). false + *error (expected vs actual) otherwise.
bool dng_build_cfa_interpolation_table(const dng_mosaic_info& mosaic_info,
                                       DngCfaInterpolationTable& table, std::string* error);
// Same builder from a bare pattern (RAF route, round 2): plane_per_site[row * columns + column] in [0, planes).
bool dng_build_cfa_interpolation_table_from_pattern(int32_t pattern_rows, int32_t pattern_columns,
                                                    const uint8_t* plane_per_site, int32_t planes,
                                                    DngCfaInterpolationTable& table, std::string* error);
// Two-by-two three-colour CFA: the only layout the fused Bayer arms and the scaled Stage 4 accept.
bool dng_cfa_interpolation_table_is_bayer(const DngCfaInterpolationTable& table);

#endif  // DNG_CFA_INTERPOLATION_TABLE_H_
