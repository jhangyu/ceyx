// Segmentation requests shared by the Stage 3 kernel call sites
// (dng_warp_halide.cpp S1-S3, raw_gpu_pipeline.cpp S6-S8). Every Stage 3
// kernel writes an interleaved RGB16 frame indexed by absolute coordinates;
// these builders give gpu_run_segmented that frame's tile domain, granules and
// the regions its inputs need (A128_SPEC.md 3.3/3.4).
#ifndef CEYX_STAGE3_SEGMENT_REQUEST_H
#define CEYX_STAGE3_SEGMENT_REQUEST_H

#include <cstdint>

#include "gpu_capability.h"
#include "gpu_segmented_dispatch.h"

namespace ceyx {

// Granule of an interleaved RGB16 output column: 32 px * 6 B = 192 B, a
// multiple of the 64 B alignment floor.
inline constexpr int64_t kStage3Rgb16GranuleX = 32;

// Request whose tile domain is the whole RGB16 output frame `dst`, with
// `dst` as its first segmented binding (crops[0] in the dispatch).
inline GpuSegmentRequest stage3_segment_request(const char *kernel, halide_buffer_t *dst) {
    GpuBindingLimits limits;
    // ponytail: the rc is not checked here; gpu_run_segmented repeats the
    // query and refuses the dispatch when it fails. The granule only needs the
    // alignment, which gpu_segment_alignment_granule floors at 64 B.
    gpu_binding_limits(&limits);
    GpuSegmentRequest request;
    request.kernel = kernel;
    request.domain = {0, 0, dst->dim[0].extent, dst->dim[1].extent};
    request.granule_x = kStage3Rgb16GranuleX;
    request.granule_y = gpu_segment_alignment_granule(
        static_cast<int64_t>(dst->dim[1].stride) * dst->type.bytes(), limits);
    request.segmented.push_back(
        {dst, GpuBindingRole::kOutput, [](const GpuRect &tile) { return tile; }});
    return request;
}

// Input read at the output pixel's own coordinates (pointwise kernels).
inline GpuSegmentBinding stage3_pointwise_input(const halide_buffer_t *src) {
    return {const_cast<halide_buffer_t *>(src), GpuBindingRole::kInput,
            [](const GpuRect &tile) { return tile; }};
}

// CFA mosaic read through a (2 * halo + 1)-wide window whose edge taps wrap by
// `repeat` (map_repeat_coord / map_repeat_coord_n).
inline GpuSegmentBinding stage3_cfa_input(const halide_buffer_t *mosaic, int64_t halo,
                                          int64_t repeat) {
    const int64_t width = mosaic->dim[0].extent;
    const int64_t height = mosaic->dim[1].extent;
    return {const_cast<halide_buffer_t *>(mosaic), GpuBindingRole::kInput,
            [=](const GpuRect &tile) {
                return gpu_region_expand_cfa(tile, halo, repeat, width, height);
            }};
}

}  // namespace ceyx

#endif  // CEYX_STAGE3_SEGMENT_REQUEST_H
