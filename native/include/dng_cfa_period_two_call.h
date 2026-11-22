#ifndef DNG_CFA_PERIOD_TWO_CALL_H_
#define DNG_CFA_PERIOD_TWO_CALL_H_

// The period-2 archives (dng_cfa_demosaic_period2, _f32) take the 64 table scalars (generator input
// `table_scalars`, an Input<int32_t[]> of DngCfaKernelTaps::kPeriodTwoScalars) between `counts` and
// `pattern_columns`, and the packer's `window_fits` flag between `height` and the output (generator-added input).
// This helper spells that argument list once for every caller, so a flag cannot disagree with its scalars.

#include <cstddef>
#include <cstdint>
#include <utility>

#include "dng_cfa_interpolation_table.h"

struct halide_buffer_t;

template <typename Kernel, size_t... Index>
int callPeriodTwoKernel(Kernel kernel, const DngCfaKernelTaps& kernel_taps, halide_buffer_t* mosaic, halide_buffer_t* taps,
                        halide_buffer_t* counts, int32_t columns, int32_t rows, int32_t width, int32_t height,
                        halide_buffer_t* output, std::index_sequence<Index...>) {
    return kernel(mosaic, taps, counts, kernel_taps.scalars[Index]..., columns, rows, width, height,
                  kernel_taps.window_fits, output);
}

#endif  // DNG_CFA_PERIOD_TWO_CALL_H_
