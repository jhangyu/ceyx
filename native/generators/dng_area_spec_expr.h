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
    Halide::Expr row_index0, col_index0;        // table index of the overlap's first row / column
};

// 1 if plane c is in [plane_begin, plane_end), else 0, as an int32 with no
// boolean step. With the GPU schedules' unroll(c), c is a constant, so this
// expression depends only on scalar inputs and Halide passes it to the kernel
// as an argument. A bool kernel argument must not exist: Halide 21's Vulkan
// backend emits it as a 1-byte OpTypeBool uniform member (invalid SPIR-V) and
// Mali reads 4 bytes, ORing neighbouring flags
// (docs/logs/2026-11-20/mainmerge/ROWCOL/ROOT_CAUSE.md).
inline Halide::Expr area_plane_flag(const AreaSpecInputs &a, Halide::Expr c) {
    return Halide::clamp(c - a.plane_begin + 1, 0, 1) * Halide::clamp(a.plane_end - c, 0, 1);
}

// target_value on the pixels the area spec targets, original elsewhere. The
// x/y test depends on the pixel and stays in the kernel; the plane test is
// applied as an all-ones/zero uint32 mask (area_plane_flag), so no bool
// reaches a kernel argument. Both values must be unsigned 16-bit.
inline Halide::Expr area_blend(const AreaSpecInputs &a, Halide::Expr x, Halide::Expr y, Halide::Expr c,
                               Halide::Expr target_value, Halide::Expr original) {
    using Halide::cast;
    Halide::Expr in_rect = y >= a.top && y < a.bottom && x >= a.left && x < a.right &&
                           (y - a.top) % a.row_pitch == 0 && (x - a.left) % a.col_pitch == 0;
    Halide::Expr rect_mask = Halide::select(in_rect, Halide::UInt(32).max(), Halide::UInt(32).min());
    Halide::Expr plane_mask = cast<uint32_t>(0 - area_plane_flag(a, c));
    Halide::Expr original_bits = cast<uint32_t>(original);
    Halide::Expr target_bits = cast<uint32_t>(target_value);
    return cast<uint16_t>(original_bits ^ ((original_bits ^ target_bits) & (rect_mask & plane_mask)));
}

// Per-row / per-column table index of a target pixel (DeltaPerRow and friends).
inline Halide::Expr area_row_index(const AreaSpecInputs &a, Halide::Expr y) {
    return a.row_index0 + (y - a.top) / a.row_pitch;
}
inline Halide::Expr area_col_index(const AreaSpecInputs &a, Halide::Expr x) {
    return a.col_index0 + (x - a.left) / a.col_pitch;
}

}  // namespace ceyx_area

#endif  // CEYX_DNG_AREA_SPEC_EXPR_H
