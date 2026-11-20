#ifndef CEYX_DNG_AREA_SPEC_EXPR_H
#define CEYX_DNG_AREA_SPEC_EXPR_H

// Which pixels a DNG SDK dng_area_spec opcode modifies, as Halide expressions
// over buffer coordinates (x, y, c). The host fills the scalars from the SDK's
// own dng_area_spec::Overlap (SDK dng_misc_opcodes.cpp), converted to buffer
// coordinates (dng_opcode_gpu_area_args in src/pipeline/dng_opcode_gpu.h).
// The overlap is already aligned to the pitch phase of the spec's area, so a
// target pixel is one at a whole number of pitches from its top-left corner,
// in planes [plane_begin, plane_end).

#include "Halide.h"

namespace ceyx_area {

struct AreaSpecInputs {
    Halide::Expr top, left, bottom, right;     // overlap, buffer coordinates, half-open
    Halide::Expr plane_begin, plane_end;
    Halide::Expr row_pitch, col_pitch;          // >= 1
};

inline Halide::Expr area_target(const AreaSpecInputs &a, Halide::Expr x, Halide::Expr y, Halide::Expr c) {
    return y >= a.top && y < a.bottom && x >= a.left && x < a.right &&
           (y - a.top) % a.row_pitch == 0 && (x - a.left) % a.col_pitch == 0 &&
           c >= a.plane_begin && c < a.plane_end;
}

}  // namespace ceyx_area

#endif  // CEYX_DNG_AREA_SPEC_EXPR_H
