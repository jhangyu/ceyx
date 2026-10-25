// Shared GPU segmentation helper: every GPU kernel call site dispatches through
// gpu_run_segmented, which keeps each storage-buffer binding within the device's
// per-binding limit (ceyx::gpu_binding_limits, gpu_capability.h).
//
// When every binding already fits, the plan is ONE tile = the whole domain and
// the dispatch callback receives the caller's own buffers: today's dispatch,
// unchanged. Otherwise the output domain is cut into tiles, every segmented
// binding is cropped (halide_device_crop) to the region that tile needs, and the
// kernel runs once per tile. A kernel whose bindings cannot be made to fit is
// refused before any dispatch: kGpuSegmentErrBindingLimit, no pixels.
//
// This planner is the ONE check that rejects an over-limit binding, the same
// code on every backend (Metal and Vulkan).

#ifndef CEYX_GPU_SEGMENTED_DISPATCH_H
#define CEYX_GPU_SEGMENTED_DISPATCH_H

#include <cstdint>
#include <functional>
#include <vector>

#include "HalideRuntime.h"
#include "ceyx_decode_into.h"
#include "gpu_capability.h"

namespace ceyx {

// Half-open rectangle in a buffer's dim-0/dim-1 coordinates (the frame the
// kernel indexes, absolute: a buffer with dim(0).min = m starts at x = m).
// A 1-D buffer uses x only (y0 = 0, y1 = 1).
struct GpuRect {
  int64_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

enum class GpuBindingRole { kInput, kOutput };

struct GpuSegmentBinding {
  // The buffer the kernel binds when not segmented (device allocation view,
  // base offset aligned to the binding offset alignment).
  halide_buffer_t *full = nullptr;
  GpuBindingRole role = GpuBindingRole::kInput;
  // Region of `full` this kernel reads (input) / writes (output) for output
  // tile `tile`. Monotone: a sub-tile gives a sub-region. The helper
  // intersects it with `full`. Not called for a one-tile plan.
  std::function<GpuRect(const GpuRect &tile)> region;
};

struct GpuSegmentRequest {
  const char *kernel = "";  // name for logs
  GpuRect domain;           // the output tile domain (x0 = y0 = 0)
  // Tile boundaries are multiples of these (the call site folds in its output
  // alignment: gpu_segment_alignment_granule of the output row/element stride).
  int64_t granule_x = 1, granule_y = 1;
  // Smallest tile every schedule accepts (the largest gpu_tile is 16).
  int64_t min_tile_x = 16, min_tile_y = 16;
  std::vector<GpuSegmentBinding> segmented;   // cropped per tile
  std::vector<const halide_buffer_t *> fixed; // bound whole on every tile: checked, never cropped
  // Kernel-allocated device frames per tile (bytes of the largest one); may be empty.
  std::function<uint64_t(const GpuRect &tile)> internal_bytes;
};

// One kernel call for `tile`. crops[i] replaces segmented[i].full (it IS
// segmented[i].full in a one-tile plan). Returns the kernel rc.
using GpuSegmentDispatch =
    std::function<int(const GpuRect &tile, halide_buffer_t *const *crops)>;

// Same value as the public kCeyxErrGpuBindingLimit (ceyx_decode_into.h).
inline constexpr int kGpuSegmentErrBindingLimit = kCeyxErrGpuBindingLimit;

// 0, kGpuSegmentErrBindingLimit (no tiling fits, or the limit query failed:
// NO dispatch issued for this kernel), or the first non-zero kernel/crop rc.
int gpu_run_segmented(const GpuSegmentRequest &request, const GpuSegmentDispatch &dispatch);

// Pure planner: tiles in dispatch order (row-major), empty = refusal. Does not
// touch device memory; the buffers' dims (min/extent/stride/type) are read only.
std::vector<GpuRect> gpu_segment_plan(const GpuSegmentRequest &request,
                                      const GpuBindingLimits &limits);

// Smallest row/column step n such that n * stride_bytes is a multiple of the
// binding offset alignment A = max(limits.offset_alignment_bytes, 64).
int64_t gpu_segment_alignment_granule(int64_t stride_bytes, const GpuBindingLimits &limits);

// Bytes a buffer's dims address: elem * (1 + sum_d (extent_d - 1) * stride_d);
// 0 when any extent is 0. Negative strides are not supported (planner refuses).
uint64_t gpu_segment_binding_span(const halide_buffer_t &buf);

// Thread-local refusal record. The reader owns the reset (same discipline as
// dngRenderStage4ResetFailureReason, dng_render_params.h).
void gpu_segment_reset_refusal();
bool gpu_segment_refused();

// Process-wide max span of any planned binding (segmented, fixed and internal)
// of every accepted plan, for the gate probe.
uint64_t gpu_segment_max_planned_binding_bytes();

// ---- Region helpers shared by the call sites (all rects half-open) ----

// CFA tap expansion: rows [y0-halo, y1-1+halo] (inclusive); a low end below 0
// becomes 0 and the high end is raised to at least min(repeat,H)-1; a high end
// >= H becomes H-1 and the low end is lowered to at most H-min(repeat,H).
// Columns likewise with W. Covers map_repeat_coord(_n) wraps.
GpuRect gpu_region_expand_cfa(const GpuRect &rect, int64_t halo, int64_t repeat, int64_t W,
                              int64_t H);

// Source rect an oriented output tile reads: maps corners (x0,y0), (x1-1,y1-1)
// through ux = a_x*x + b_x*y + c_x, uy = a_y*x + b_y*y + c_y (coeffs order
// {a_x, b_x, c_x, a_y, b_y, c_y} as ceyx_orient_affine_coeffs), min/max per
// axis, clamped to [0,src_w-1] x [0,src_h-1].
GpuRect gpu_region_orient_source(const GpuRect &tile, const int32_t coeffs[6], int64_t src_w,
                                 int64_t src_h);

// Box-filter source rect of an unoriented output rect u (scaled kernels):
// columns [u.x0*sw/ow, min(sw-1, (u.x1-1)*sw/ow + ceil(sw/ow))] inclusive, rows
// likewise with sh/oh.
GpuRect gpu_region_box_source(const GpuRect &u, int64_t sw, int64_t sh, int64_t ow, int64_t oh);

}  // namespace ceyx

#endif  // CEYX_GPU_SEGMENTED_DISPATCH_H
