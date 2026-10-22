/**
 * dng_mosaic_halide.h
 *
 * Phase 5.3 - Halide-based Demosaicing Header
 *
 * Provides C interface for Halide-based demosaicing algorithms.
 */

#ifndef __DNG_MOSAIC_HALIDE_H__
#define __DNG_MOSAIC_HALIDE_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * CFA phase convention shared by every entry in this header (2026-08-16).
 *
 * `red_x` / `red_y` are the column / row parity of the red CFA site: red lives
 * wherever `x % 2 == red_x` and `y % 2 == red_y`, blue at the diagonally
 * opposite parity, green on the other two. The four standard Bayer phases map
 * as: RGGB=(0,0), GRBG=(1,0), GBRG=(0,1), BGGR=(1,1). Values outside {0,1}
 * are normalized to 0 (RGGB).
 *
 * Callers must derive the phase from the file's CFAPattern tag; passing (0,0)
 * unconditionally is the pre-2026-08-16 bug that mis-colored every non-RGGB
 * sensor.
 */

/**
 * Halide AOT bilinear demosaic entry.
 *
 * @return 1 on success, 0 on failure.
 */
int demosaic_bilinear_halide_aot(const uint16_t* input,
                                 int width,
                                 int height,
                                 uint16_t* output,
                                 int red_x,
                                 int red_y);

#ifdef __cplusplus
}
#endif

#endif /* __DNG_MOSAIC_HALIDE_H__ */
