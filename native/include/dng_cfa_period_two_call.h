#ifndef DNG_CFA_PERIOD_TWO_CALL_H_
#define DNG_CFA_PERIOD_TWO_CALL_H_

// The period-2 archives (dng_cfa_demosaic_period2, _f32) take the 64 table scalars (generator input
// `table_scalars`, an Input<int32_t[]> of DngCfaKernelTaps::kPeriodTwoScalars) between `counts` and
// `pattern_columns`. This helper spells that argument list once for every caller.

#include <cstddef>
#include <cstdint>
#include <utility>

struct halide_buffer_t;

template <typename Kernel, size_t... Index>
int callPeriodTwoKernel(Kernel kernel, const int32_t* scalars, halide_buffer_t* mosaic, halide_buffer_t* taps,
                        halide_buffer_t* counts, int32_t columns, int32_t rows, int32_t width, int32_t height,
                        halide_buffer_t* output, std::index_sequence<Index...>) {
    return kernel(mosaic, taps, counts, scalars[Index]..., columns, rows, width, height, output);
}

#endif  // DNG_CFA_PERIOD_TWO_CALL_H_
