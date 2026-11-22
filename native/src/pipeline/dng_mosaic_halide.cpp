#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "HalideBuffer.h"
#include "dng_cfa_demosaic_period2.h"
#include "dng_cfa_interpolation_table.h"
#include "dng_cfa_period_two_call.h"

namespace {

using Halide::Runtime::Buffer;

// CFA phase normalization: red_x / red_y are the column / row parity of the
// red CFA site. Anything outside {0,1} is a caller bug; clamp to the RGGB
// default rather than feeding an out-of-range value into the kernel.
inline int normalizePhase(int v) {
    return (v == 1) ? 1 : 0;
}

constexpr int kPatternSize = 2;
constexpr int kColourPlanes = 3;
constexpr uint8_t kRedPlane = 0;
constexpr uint8_t kGreenPlane = 1;
constexpr uint8_t kBluePlane = 2;

bool runDemosaicBilinearAot(const uint16_t* input,
                            int width,
                            int height,
                            uint16_t* output,
                            int red_x,
                            int red_y) {
    if (!input || !output || width <= 0 || height <= 0) {
        return false;
    }

    // The 2x2 Bayer table of this phase: red at (red_x, red_y), blue at the
    // diagonally opposite parity, green on the other two sites.
    const int phase_x = normalizePhase(red_x);
    const int phase_y = normalizePhase(red_y);
    uint8_t plane_per_site[kPatternSize * kPatternSize];
    for (int row = 0; row < kPatternSize; ++row) {
        for (int column = 0; column < kPatternSize; ++column) {
            const bool red_column = column == phase_x;
            const bool red_row = row == phase_y;
            plane_per_site[row * kPatternSize + column] =
                (red_column && red_row) ? kRedPlane : (!red_column && !red_row) ? kBluePlane : kGreenPlane;
        }
    }
    DngCfaInterpolationTable table;
    DngCfaKernelTaps kernel_taps;
    std::string error;
    if (!dng_build_cfa_interpolation_table_from_pattern(kPatternSize, kPatternSize, plane_per_site, kColourPlanes,
                                                        table, &error) ||
        !dng_pack_cfa_kernel_taps(table, kernel_taps, &error)) {
        return false;
    }
    const int phases = kPatternSize * kPatternSize;
    Buffer<int32_t> taps_buf(kernel_taps.taps.data(), DngCfaKernelTaps::kWordsPerTap, DngCfaKernelTaps::kKernelSlots,
                             kColourPlanes, phases);
    Buffer<int32_t> counts_buf(table.counts.data(), kColourPlanes, phases);
    taps_buf.set_host_dirty();
    counts_buf.set_host_dirty();

    Buffer<uint16_t> src_buf(const_cast<uint16_t*>(input), width, height);
    Buffer<uint16_t> dst_buf =
        Buffer<uint16_t>::make_interleaved(output, width, height, kColourPlanes);
    src_buf.set_host_dirty();
    dst_buf.set_host_dirty(false);

    const int result = callPeriodTwoKernel(dng_cfa_demosaic_period2, kernel_taps.scalars.data(), src_buf.raw_buffer(),
                                           taps_buf.raw_buffer(), counts_buf.raw_buffer(), kPatternSize, kPatternSize,
                                           width, height, dst_buf.raw_buffer(),
                                           std::make_index_sequence<DngCfaKernelTaps::kPeriodTwoScalars>{});
    if (result != 0) {
        return false;
    }
    if (dst_buf.copy_to_host() != 0) {
        return false;
    }

    return true;
}

}  // namespace

extern "C" int demosaic_bilinear_halide_aot(const uint16_t* input,
                                             int width,
                                             int height,
                                             uint16_t* output,
                                             int red_x,
                                             int red_y) {
    return runDemosaicBilinearAot(input, width, height, output, red_x, red_y) ? 1 : 0;
}
