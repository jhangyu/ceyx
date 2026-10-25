// Shared GPU segmentation helper. Contract and algorithm: gpu_segmented_dispatch.h.

#include "gpu_segmented_dispatch.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <numeric>

#include "dng_halide_device.h"

namespace ceyx {
namespace {

// Floor of the binding offset alignment: Metal reports none, and 64 B keeps
// every crop offset valid for any device's minStorageBufferOffsetAlignment up to 64.
constexpr uint64_t kMinBindingOffsetAlignmentBytes = 64;

thread_local bool t_refused = false;
std::atomic<uint64_t> g_max_planned_binding_bytes{0};

uint64_t alignment_of(const GpuBindingLimits &limits) {
  return std::max<uint64_t>(limits.offset_alignment_bytes, kMinBindingOffsetAlignmentBytes);
}

int64_t round_up(int64_t v, int64_t g) { return (v + g - 1) / g * g; }
int64_t floor_to(int64_t v, int64_t g) { return v / g * g; }

// One crop's geometry relative to its full buffer: per-dim min/extent and the
// byte offset of its first element from the full buffer's first element.
struct CropShape {
  std::vector<halide_dimension_t> dims;
  int64_t offset_bytes = 0;
  uint64_t span_bytes = 0;
};

uint64_t span_of(int elem, const halide_dimension_t *dims, int dimensions) {
  uint64_t last = 0;
  for (int d = 0; d < dimensions; ++d) {
    if (dims[d].extent <= 0) return 0;
    last += static_cast<uint64_t>(dims[d].extent - 1) * static_cast<uint64_t>(dims[d].stride);
  }
  return static_cast<uint64_t>(elem) * (1 + last);
}

bool has_negative_stride(const halide_buffer_t &buf) {
  for (int d = 0; d < buf.dimensions; ++d) {
    if (buf.dim[d].stride < 0) return true;
  }
  return false;
}

// Crop of `full` for region r (already in full's coordinates), per the rules
// in the header: inputs keep whole rows (>= 2 dims) with the row start rounded
// down to an aligned row, or (1 dim) an element start rounded down to an
// aligned element; outputs are exactly r. Returns false when r is empty after
// intersecting with full.
bool shape_crop(const halide_buffer_t &full, GpuBindingRole role, GpuRect r,
                const GpuBindingLimits &limits, CropShape *out) {
  const int elem = full.type.bytes();
  out->dims.assign(full.dim, full.dim + full.dimensions);
  auto &dims = out->dims;
  const int64_t fx0 = dims[0].min, fx1 = fx0 + dims[0].extent;
  r.x0 = std::max(r.x0, fx0);
  r.x1 = std::min(r.x1, fx1);
  if (r.x1 <= r.x0) return false;
  int64_t fy0 = 0, fy1 = 1;
  if (full.dimensions >= 2) {
    fy0 = dims[1].min;
    fy1 = fy0 + dims[1].extent;
    r.y0 = std::max(r.y0, fy0);
    r.y1 = std::min(r.y1, fy1);
    if (r.y1 <= r.y0) return false;
  }
  if (role == GpuBindingRole::kInput) {
    if (full.dimensions >= 2) {
      const int64_t g = gpu_segment_alignment_granule(int64_t{dims[1].stride} * elem, limits);
      const int64_t y0 = fy0 + floor_to(r.y0 - fy0, g);
      dims[1].min = static_cast<int32_t>(y0);
      dims[1].extent = static_cast<int32_t>(r.y1 - y0);
    } else {
      const int64_t g = gpu_segment_alignment_granule(int64_t{dims[0].stride} * elem, limits);
      const int64_t x0 = fx0 + floor_to(r.x0 - fx0, g);
      dims[0].min = static_cast<int32_t>(x0);
      dims[0].extent = static_cast<int32_t>(r.x1 - x0);
    }
  } else {
    dims[0].min = static_cast<int32_t>(r.x0);
    dims[0].extent = static_cast<int32_t>(r.x1 - r.x0);
    if (full.dimensions >= 2) {
      dims[1].min = static_cast<int32_t>(r.y0);
      dims[1].extent = static_cast<int32_t>(r.y1 - r.y0);
    }
  }
  int64_t offset_elems = 0;
  for (int d = 0; d < full.dimensions; ++d) {
    offset_elems += int64_t{dims[d].min - full.dim[d].min} * dims[d].stride;
  }
  out->offset_bytes = offset_elems * elem;
  out->span_bytes = span_of(elem, dims.data(), full.dimensions);
  return true;
}

// Tile starts along one axis of extent n (relative to 0): multiples of step;
// a last tile shorter than minlen starts at floor_to(n - minlen, gran) instead
// (the previous tile shrinks; a start that collapses onto the previous one is
// dropped, merging the two).
std::vector<int64_t> axis_starts(int64_t n, int64_t step, int64_t minlen, int64_t gran) {
  std::vector<int64_t> starts;
  for (int64_t s = 0; s < n; s += step) starts.push_back(s);
  if (starts.size() > 1 && n - starts.back() < minlen) {
    const int64_t moved = std::max<int64_t>(floor_to(n - minlen, gran), 0);
    starts.back() = moved;
    if (starts.back() <= starts[starts.size() - 2]) starts.pop_back();
  }
  return starts;
}

// Candidate tile sizes along one axis: max(round_up(ceil(n / 2^k), g), max(minlen, g))
// for k = 0, 1, ... until the size stops shrinking.
std::vector<int64_t> axis_candidates(int64_t n, int64_t g, int64_t minlen) {
  std::vector<int64_t> sizes;
  const int64_t floor_size = std::max(minlen, g);
  for (int k = 0; k < 63; ++k) {
    const int64_t d = int64_t{1} << k;
    const int64_t s = std::max(round_up((n + d - 1) / d, g), floor_size);
    if (!sizes.empty() && s >= sizes.back()) break;
    sizes.push_back(s);
  }
  return sizes;
}

struct Failure {
  int binding = -1;  // index into segmented, then fixed; -2 = internal
  uint64_t span = 0;
  bool misaligned_output = false;
};

// Every binding of `tile` fits: spans <= L and every crop offset % A == 0.
bool tile_fits(const GpuSegmentRequest &req, const GpuRect &tile, const GpuBindingLimits &limits,
               uint64_t *max_span, Failure *fail) {
  const uint64_t L = limits.max_binding_bytes;
  const uint64_t A = alignment_of(limits);
  for (size_t i = 0; i < req.segmented.size(); ++i) {
    const auto &b = req.segmented[i];
    CropShape shape;
    if (!shape_crop(*b.full, b.role, b.region(tile), limits, &shape)) continue;
    if (shape.span_bytes > L || shape.offset_bytes % static_cast<int64_t>(A) != 0) {
      fail->binding = static_cast<int>(i);
      fail->span = shape.span_bytes;
      fail->misaligned_output =
          shape.span_bytes <= L && b.role == GpuBindingRole::kOutput;
      return false;
    }
    *max_span = std::max(*max_span, shape.span_bytes);
  }
  if (req.internal_bytes) {
    const uint64_t internal = req.internal_bytes(tile);
    if (internal > L) {
      fail->binding = -2;
      fail->span = internal;
      return false;
    }
    *max_span = std::max(*max_span, internal);
  }
  return true;
}

void note_max(uint64_t span) {
  uint64_t prev = g_max_planned_binding_bytes.load(std::memory_order_relaxed);
  while (span > prev &&
         !g_max_planned_binding_bytes.compare_exchange_weak(prev, span, std::memory_order_relaxed)) {
  }
}

struct Plan {
  std::vector<GpuRect> tiles;
  uint64_t max_span = 0;
  int64_t tile_w = 0, tile_h = 0;
  bool one_tile = false;
  Failure fail;  // the binding that did not fit in the finest tiling tried
  int64_t min_tile_w = 0, min_tile_h = 0;
};

Plan make_plan(const GpuSegmentRequest &req, const GpuBindingLimits &limits) {
  Plan plan;
  const uint64_t L = limits.max_binding_bytes;
  const int64_t W = req.domain.x1 - req.domain.x0;
  const int64_t H = req.domain.y1 - req.domain.y0;
  if (L == 0 || W <= 0 || H <= 0) return plan;

  for (const auto &b : req.segmented) {
    if (b.full == nullptr || has_negative_stride(*b.full)) return plan;
  }
  uint64_t fixed_max = 0;
  for (size_t i = 0; i < req.fixed.size(); ++i) {
    const uint64_t s = gpu_segment_binding_span(*req.fixed[i]);
    if (s > L) {
      plan.fail.binding = static_cast<int>(req.segmented.size() + i);
      plan.fail.span = s;
      return plan;
    }
    fixed_max = std::max(fixed_max, s);
  }

  // One-tile test: the caller's buffers bound whole = today's dispatch.
  {
    uint64_t max_span = fixed_max;
    bool fits = true;
    for (const auto &b : req.segmented) {
      const uint64_t s = gpu_segment_binding_span(*b.full);
      max_span = std::max(max_span, s);
      if (s > L) fits = false;
    }
    if (req.internal_bytes) {
      const uint64_t internal = req.internal_bytes(req.domain);
      max_span = std::max(max_span, internal);
      if (internal > L) fits = false;
    }
    if (fits) {
      plan.tiles.push_back(req.domain);
      plan.max_span = max_span;
      plan.tile_w = W;
      plan.tile_h = H;
      plan.one_tile = true;
      return plan;
    }
  }

  const int64_t gx = std::max<int64_t>(req.granule_x, 1);
  const int64_t gy = std::max<int64_t>(req.granule_y, 1);
  const int64_t min_x = std::max(req.min_tile_x, gx);
  const int64_t min_y = std::max(req.min_tile_y, gy);
  struct Candidate {
    int64_t tw, th, count;
  };
  std::vector<Candidate> candidates;
  for (int64_t th : axis_candidates(H, gy, req.min_tile_y)) {
    for (int64_t tw : axis_candidates(W, gx, req.min_tile_x)) {
      candidates.push_back({tw, th, ((W + tw - 1) / tw) * ((H + th - 1) / th)});
    }
  }
  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const Candidate &a, const Candidate &b) {
                     return a.count != b.count ? a.count < b.count : a.th > b.th;
                   });

  for (const Candidate &c : candidates) {
    const std::vector<int64_t> ys = axis_starts(H, c.th, min_y, gy);
    const std::vector<int64_t> xs = axis_starts(W, c.tw, min_x, gx);
    std::vector<GpuRect> tiles;
    uint64_t max_span = fixed_max;
    bool all_fit = true;
    for (size_t yi = 0; yi < ys.size() && all_fit; ++yi) {
      const int64_t y1 = yi + 1 < ys.size() ? ys[yi + 1] : H;
      for (size_t xi = 0; xi < xs.size(); ++xi) {
        const int64_t x1 = xi + 1 < xs.size() ? xs[xi + 1] : W;
        const GpuRect tile{req.domain.x0 + xs[xi], req.domain.y0 + ys[yi], req.domain.x0 + x1,
                           req.domain.y0 + y1};
        if (!tile_fits(req, tile, limits, &max_span, &plan.fail)) {
          all_fit = false;
          plan.min_tile_w = c.tw;
          plan.min_tile_h = c.th;
          break;
        }
        tiles.push_back(tile);
      }
    }
    if (all_fit) {
      plan.tiles = std::move(tiles);
      plan.max_span = max_span;
      plan.tile_w = c.tw;
      plan.tile_h = c.th;
      return plan;
    }
  }
  return plan;
}

void refuse(const GpuSegmentRequest &req, const GpuBindingLimits &limits, const Plan &plan) {
  t_refused = true;
  std::fprintf(stderr,
               "gpu|ev=segment_refused|kernel=%s|limit=%" PRIu64 "|align=%" PRIu64
               "|binding=%d|span=%" PRIu64 "|min_tile=%" PRId64 "x%" PRId64 "%s\n",
               req.kernel, limits.max_binding_bytes, alignment_of(limits), plan.fail.binding,
               plan.fail.span, plan.min_tile_w, plan.min_tile_h,
               plan.fail.misaligned_output ? "|reason=misaligned output" : "");
}

// Give every segmented binding a device allocation, exactly as the generated
// pipeline would on entry: inputs are copied up (host-dirty or no device),
// outputs get device memory. Only needed before cropping (multi-tile plans).
int materialize(const GpuSegmentRequest &req) {
  const halide_device_interface_t *iface = dng_halide_gpu_device_interface();
  for (const auto &b : req.segmented) {
    halide_buffer_t *buf = b.full;
    const bool host_dirty = (buf->flags & halide_buffer_flag_host_dirty) != 0;
    int rc = 0;
    if (b.role == GpuBindingRole::kInput) {
      if (buf->device == 0 || host_dirty) {
        rc = halide_copy_to_device(nullptr, buf, buf->device_interface ? buf->device_interface : iface);
      }
    } else if (buf->device == 0) {
      rc = halide_device_malloc(nullptr, buf, iface);
    }
    if (rc != 0) {
      std::fprintf(stderr, "gpu|ev=segment_materialize_failed|kernel=%s|rc=%d\n", req.kernel, rc);
      return rc;
    }
  }
  return 0;
}

}  // namespace

int64_t gpu_segment_alignment_granule(int64_t stride_bytes, const GpuBindingLimits &limits) {
  const int64_t A = static_cast<int64_t>(alignment_of(limits));
  if (stride_bytes <= 0) return 1;
  return A / std::gcd(A, stride_bytes);
}

uint64_t gpu_segment_binding_span(const halide_buffer_t &buf) {
  return span_of(buf.type.bytes(), buf.dim, buf.dimensions);
}

void gpu_segment_reset_refusal() { t_refused = false; }
bool gpu_segment_refused() { return t_refused; }

uint64_t gpu_segment_max_planned_binding_bytes() {
  return g_max_planned_binding_bytes.load(std::memory_order_relaxed);
}

std::vector<GpuRect> gpu_segment_plan(const GpuSegmentRequest &request,
                                      const GpuBindingLimits &limits) {
  return make_plan(request, limits).tiles;
}

GpuRect gpu_region_expand_cfa(const GpuRect &rect, int64_t halo, int64_t repeat, int64_t W,
                              int64_t H) {
  // Inclusive [lo, hi] on one axis of size n.
  auto expand = [&](int64_t lo, int64_t hi, int64_t n, int64_t *out_lo, int64_t *out_hi) {
    lo -= halo;
    hi += halo;
    const int64_t r = std::min(repeat, n);
    if (lo < 0) {
      lo = 0;
      hi = std::max(hi, r - 1);
    }
    if (hi >= n) {
      hi = n - 1;
      lo = std::min(lo, n - r);
    }
    *out_lo = std::max<int64_t>(lo, 0);
    *out_hi = std::min(hi, n - 1);
  };
  int64_t x0, x1, y0, y1;
  expand(rect.x0, rect.x1 - 1, W, &x0, &x1);
  expand(rect.y0, rect.y1 - 1, H, &y0, &y1);
  return {x0, y0, x1 + 1, y1 + 1};
}

GpuRect gpu_region_orient_source(const GpuRect &tile, const int32_t coeffs[6], int64_t src_w,
                                 int64_t src_h) {
  const int64_t xs[2] = {tile.x0, tile.x1 - 1};
  const int64_t ys[2] = {tile.y0, tile.y1 - 1};
  int64_t ux_lo = INT64_MAX, ux_hi = INT64_MIN, uy_lo = INT64_MAX, uy_hi = INT64_MIN;
  for (int64_t x : xs) {
    for (int64_t y : ys) {
      const int64_t ux = coeffs[0] * x + coeffs[1] * y + coeffs[2];
      const int64_t uy = coeffs[3] * x + coeffs[4] * y + coeffs[5];
      ux_lo = std::min(ux_lo, ux);
      ux_hi = std::max(ux_hi, ux);
      uy_lo = std::min(uy_lo, uy);
      uy_hi = std::max(uy_hi, uy);
    }
  }
  auto clampv = [](int64_t v, int64_t hi) { return std::clamp<int64_t>(v, 0, hi); };
  return {clampv(ux_lo, src_w - 1), clampv(uy_lo, src_h - 1), clampv(ux_hi, src_w - 1) + 1,
          clampv(uy_hi, src_h - 1) + 1};
}

GpuRect gpu_region_box_source(const GpuRect &u, int64_t sw, int64_t sh, int64_t ow, int64_t oh) {
  const int64_t sow = std::max<int64_t>(ow, 1), soh = std::max<int64_t>(oh, 1);
  const int64_t x0 = u.x0 * sw / sow;
  const int64_t x1 = std::min(sw - 1, (u.x1 - 1) * sw / sow + (sw + sow - 1) / sow);
  const int64_t y0 = u.y0 * sh / soh;
  const int64_t y1 = std::min(sh - 1, (u.y1 - 1) * sh / soh + (sh + soh - 1) / soh);
  return {x0, y0, x1 + 1, y1 + 1};
}

int gpu_run_segmented(const GpuSegmentRequest &request, const GpuSegmentDispatch &dispatch) {
  GpuBindingLimits limits;
  const int limits_rc = gpu_binding_limits(&limits);
  if (limits_rc != 0) {
    t_refused = true;
    std::fprintf(stderr, "gpu|ev=segment_refused|kernel=%s|reason=binding limit query rc=%d\n",
                 request.kernel, limits_rc);
    return kGpuSegmentErrBindingLimit;
  }
  const Plan plan = make_plan(request, limits);
  if (plan.tiles.empty()) {
    refuse(request, limits, plan);
    return kGpuSegmentErrBindingLimit;
  }
  note_max(plan.max_span);

  std::vector<halide_buffer_t *> fulls;
  fulls.reserve(request.segmented.size());
  for (const auto &b : request.segmented) fulls.push_back(b.full);
  if (plan.one_tile) return dispatch(request.domain, fulls.data());

  std::fprintf(stderr,
               "gpu|ev=segment|kernel=%s|tiles=%zu|tile=%" PRId64 "x%" PRId64 "|max_binding=%" PRIu64
               "|internal=%" PRIu64 "|limit=%" PRIu64 "\n",
               request.kernel, plan.tiles.size(), plan.tile_w, plan.tile_h, plan.max_span,
               request.internal_bytes ? request.internal_bytes(plan.tiles.front()) : uint64_t{0},
               limits.max_binding_bytes);

  if (const int rc = materialize(request); rc != 0) return rc;

  const size_t n = request.segmented.size();
  std::vector<CropShape> shapes(n);
  std::vector<halide_buffer_t> crop_bufs(n);
  std::vector<halide_buffer_t *> crops(n);
  for (const GpuRect &tile : plan.tiles) {
    size_t made = 0;
    int rc = 0;
    for (; made < n; ++made) {
      const auto &b = request.segmented[made];
      halide_buffer_t &crop = crop_bufs[made];
      if (!shape_crop(*b.full, b.role, b.region(tile), limits, &shapes[made])) {
        // An empty region: the kernel does not touch this binding for this
        // tile; bind the smallest valid view (first aligned row/element).
        GpuRect first{b.full->dim[0].min, 0, b.full->dim[0].min + 1, 1};
        if (b.full->dimensions >= 2) {
          first.y0 = b.full->dim[1].min;
          first.y1 = first.y0 + 1;
        }
        shape_crop(*b.full, b.role, first, limits, &shapes[made]);
      }
      crop = *b.full;
      crop.dim = shapes[made].dims.data();
      crop.host = b.full->host ? b.full->host + shapes[made].offset_bytes : nullptr;
      crop.device = 0;
      crop.device_interface = nullptr;
      crop.flags = 0;
      rc = halide_device_crop(nullptr, b.full, &crop);
      if (rc != 0) {
        std::fprintf(stderr, "gpu|ev=segment_crop_failed|kernel=%s|binding=%zu|rc=%d\n",
                     request.kernel, made, rc);
        break;
      }
      crops[made] = &crop;
    }
    if (rc == 0) rc = dispatch(tile, crops.data());
    for (size_t i = 0; i < made; ++i) {
      const int release_rc = halide_device_release_crop(nullptr, crops[i]);
      if (release_rc != 0) {
        std::fprintf(stderr, "gpu|ev=segment_release_failed|kernel=%s|binding=%zu|rc=%d\n",
                     request.kernel, i, release_rc);
        if (rc == 0) rc = release_rc;
      }
    }
    if (rc != 0) return rc;
  }
  for (const auto &b : request.segmented) {
    if (b.role == GpuBindingRole::kOutput) {
      b.full->flags = (b.full->flags & ~uint64_t{halide_buffer_flag_host_dirty}) |
                      uint64_t{halide_buffer_flag_device_dirty};
    }
  }
  return 0;
}

}  // namespace ceyx
