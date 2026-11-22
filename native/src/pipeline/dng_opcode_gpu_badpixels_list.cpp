// FixBadPixelsList on the GPU opcode chain (kernels
// generators/DngOpcodeBadPixelsListGenerator.cpp). Any opcode list.
//
// The SDK (dng_bad_pixels.cpp, dng_opcode_FixBadPixelsList::ProcessArea) runs
// per SDK tile on a padded copy of the source: point fixes, then rectangle
// fixes in list order, then copies the tile out. Every decision it takes from
// the list alone is taken here with the SDK's own dng_bad_pixel_list methods
// and passed to the kernels as codes:
//  1. points kernel: new buffer = source with every bad point fixed (each
//     point value reads only original pixels, so one pass over the image);
//  2. per SDK tile that a rectangle overlaps: the rectangle kernel replays the
//     SDK rectangle pass of that tile, serially and in SDK order, on a scratch
//     copy of the point-pass image, and the tile is copied into the result.
//     Serial per tile because FixSingleRow writes (row - 4, column + 4)
//     (dng_bad_pixels.cpp:1567, unchanged in Adobe DNG SDK 1.7.1 :1515) and
//     later fixes of the same tile read those writes.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include <dng_bad_pixels.h>
#include <dng_exceptions.h>
#include <dng_host.h>
#include <dng_memory_stream.h>
#include <dng_opcodes.h>

#include "HalideBuffer.h"
#include "dng_bad_pixels_list_codes.h"
#include "dng_halide_device.h"
#include "dng_opcode_bad_pixels_list_points.h"
#include "dng_opcode_bad_pixels_list_rects.h"
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_badpixels_input.h"
#include "dng_opcode_gpu_kinds.h"
#include "dng_sdk_tile_extent.h"
#include "gpu_segmented_dispatch.h"
#include "gpu_transfer_counters.h"
#include "stage3_segment_request.h"

using Halide::Runtime::Buffer;

namespace {

using namespace dng_bad_pixels_list;

// dng_opcode_FixBadPixelsList kBadPointPadding (dng_bad_pixels.h:222) and
// SrcRepeat (2, 2) (:823-829); kBadRectPadding is kRectanglePadding.
constexpr int32 kPointPadding = 2;
constexpr int32 kSourceRepeat = 2;
// winningSetCode result when no set has a valid entry.
constexpr int32_t kNoWinningSet = -1;

bool isGreen(const dng_point &pt, uint32 phase) {
  return ((static_cast<uint32>(pt.v) + static_cast<uint32>(pt.h) + phase + (phase >> 1)) & 1u) ==
         0;
}

// The SDK's offset-set walk of FixClusteredPixel (:1117-1160, index = the
// point's index) and FixClusteredRect (:1700-1745, index = kNoIndex): skip the
// odd sets on red/blue, take the first set with a valid entry. The validity is
// IsPointValid, so it depends on the list and the bounds only.
int32_t winningSetCode(const dng_bad_pixel_list &list, const dng_point &pt,
                       const dng_rect &bounds, uint32 index, bool green, int set_count,
                       int set_size) {
  for (int set = 0; set < set_count; ++set) {
    if (!green && (kOffsets[set][0][0] & 1) == 1) continue;
    int32_t mask = 0;
    for (int entry = 0; entry < set_size; ++entry) {
      const dng_point offset(kOffsets[set][entry][0], kOffsets[set][entry][1]);
      if (offset.v == 0 && offset.h == 0) break;
      if (list.IsPointValid(pt + offset, bounds, index)) mask |= 1 << entry;
    }
    if (mask != 0) return set | (mask << kCodeMaskShift);
  }
  return kNoWinningSet;
}

bool pointInside(const dng_point &pt, const dng_rect &r) {
  return pt.v >= r.t && pt.h >= r.l && pt.v < r.b && pt.h < r.r;
}

// A host parameter array as a device buffer held by the chain (kernels run
// asynchronously). nullptr after a stderr message when the upload fails.
template <typename T>
std::shared_ptr<Buffer<T>> uploadParameters(const std::vector<T> &values, int fields,
                                            const char *what, DngDeviceOpcodeChain &chain) {
  const int count = std::max<int>(1, static_cast<int>(values.size()) / fields);
  auto buffer = fields == 1 ? std::make_shared<Buffer<T>>(count)
                            : std::make_shared<Buffer<T>>(fields, count);
  std::fill(buffer->data(), buffer->data() + buffer->number_of_elements(), T(0));
  std::copy(values.begin(), values.end(), buffer->data());
  buffer->set_host_dirty();
  if (buffer->copy_to_device(dng_halide_gpu_device_interface()) != 0) {
    std::fprintf(stderr, "[OpcodeGpu] FixBadPixelsList %s upload failed (%zu values)\n", what,
                 values.size());
    return nullptr;
  }
  chain.hold(buffer);
  return buffer;
}

// The opcode's list and Bayer phase. fList and fBayerPhase are private; the
// opcode's own serialization (PutData: byte count, phase, point count,
// rectangle count, points v h, rectangles t l b r) is the one public reader.
// False with a stderr message when the byte count does not match.
bool readBadPixelList(dng_host &host, const dng_opcode &opcode, dng_bad_pixel_list &list,
                      uint32 &phase) {
  dng_memory_stream stream(host.Allocator());
  opcode.PutData(stream);
  stream.SetReadPosition(0);
  const uint32 byte_count = stream.Get_uint32();
  phase = stream.Get_uint32();
  const uint32 point_count = stream.Get_uint32();
  const uint32 rectangle_count = stream.Get_uint32();
  const uint64 expected_bytes =
      12 + 8 * static_cast<uint64>(point_count) + 16 * static_cast<uint64>(rectangle_count);
  if (byte_count != expected_bytes) {
    std::fprintf(stderr,
                 "[OpcodeGpu] FixBadPixelsList data: expected %llu bytes for %u points and %u "
                 "rectangles, got %u\n",
                 static_cast<unsigned long long>(expected_bytes), static_cast<unsigned>(point_count),
                 static_cast<unsigned>(rectangle_count), static_cast<unsigned>(byte_count));
    return false;
  }
  for (uint32 i = 0; i < point_count; ++i) {
    dng_point pt;
    pt.v = stream.Get_int32();
    pt.h = stream.Get_int32();
    list.AddPoint(pt);
  }
  for (uint32 i = 0; i < rectangle_count; ++i) {
    dng_rect r;
    r.t = stream.Get_int32();
    r.l = stream.Get_int32();
    r.b = stream.Get_int32();
    r.r = stream.Get_int32();
    list.AddRect(r);
  }
  list.Sort();  // the opcode's list is sorted already; keeps the SDK search order
  return true;
}

}  // namespace

bool dng_opcode_gpu_fix_bad_pixels_list(dng_host &host, dng_negative &, dng_opcode &opcode,
                                        DngDeviceOpcodeChain &chain) {
  const DngDeviceImage source = chain.current();
  // dng_filter_opcode::Apply does nothing on empty bounds; Prepare
  // (dng_bad_pixels.cpp:832-860) checks the input otherwise. The buffer type
  // is the image type (dng_opcodes.h:423).
  if (source.bounds.IsEmpty()) return true;
  dng_opcode_gpu_require_bad_pixel_input(source);

  dng_bad_pixel_list list;
  uint32 phase = 0;
  if (!readBadPixelList(host, opcode, list, phase)) return false;

  const dng_rect &bounds = source.bounds;
  const int32_t width = static_cast<int32_t>(bounds.W());
  const int32_t height = static_cast<int32_t>(bounds.H());
  const int32_t green_parity = static_cast<int32_t>(
      (static_cast<uint32>(bounds.t) + static_cast<uint32>(bounds.l) + phase + (phase >> 1)) & 1u);

  // Points (ProcessArea :1795-1840). Points outside the image only land in the
  // tile padding, which RepeatSubArea overwrites (:1847-1853); duplicates get
  // the same value; a point with no valid neighbour is left as is.
  std::vector<int32_t> points;
  for (uint32 i = 0; i < list.PointCount(); ++i) {
    const dng_point pt = list.Point(i);
    if (i > 0 && list.Point(i - 1) == pt) continue;
    if (!pointInside(pt, bounds)) continue;
    const bool isolated = list.IsPointIsolated(i, kPointPadding) &&
                          pt.v >= bounds.t + kPointPadding && pt.h >= bounds.l + kPointPadding &&
                          pt.v < bounds.b - kPointPadding && pt.h < bounds.r - kPointPadding;
    const int32_t code = isolated ? kCodeIsolated
                                  : winningSetCode(list, pt, bounds, i, isGreen(pt, phase),
                                                   kPointOffsetSets, kPointOffsetSetSize);
    if (code == kNoWinningSet) continue;
    points.insert(points.end(), {pt.h - bounds.l, pt.v - bounds.t, code});
  }

  // Rectangles (ProcessArea :1843-1906): the mode of each, the codes of the
  // clustered ones' pixels, and the items of every SDK tile, in list order.
  struct TileWork {
    int32_t x0, y0, x1, y1;
    int32_t item_begin, item_count, max_area;
  };
  std::vector<int32_t> items;
  std::vector<uint16_t> plans;
  std::vector<TileWork> tiles;
  if (list.RectCount() != 0) {
    struct Rectangle {
      int32_t mode;
      dng_rect inside;  // rectangle & bounds, buffer coordinates
      int32_t plan_base;
    };
    std::vector<Rectangle> rectangles;
    for (uint32 n = 0; n < list.RectCount(); ++n) {
      const dng_rect r = list.Rect(n);
      const dng_rect inside = r & bounds;
      if (inside.IsEmpty()) continue;
      const bool isolated = list.IsRectIsolated(n, kRectanglePadding);
      int32_t mode = kModeClustered;
      if (isolated && r.r == r.l + 1 && r.l >= bounds.l + kSourceRepeat &&
          r.r <= bounds.r - kSourceRepeat) {
        mode = kModeSingleColumn;
      } else if (isolated && r.b == r.t + 1 && r.t >= bounds.t + kSourceRepeat &&
                 r.b <= bounds.b - kSourceRepeat) {
        mode = kModeSingleRow;
      }
      // The kernel indexes `plans` with int32 (Halide buffer coordinates), so
      // the codes of all clustered rectangles together stay below 2^31.
      // ponytail: overlapping clustered rectangles each keep their own codes;
      // a list whose clustered rectangles cover more than 2^31 pixels in total
      // (e.g. 21 whole-image rectangles on a 100 MP image) is refused here.
      // Share codes per pixel if such lists ever matter.
      const uint64_t plan_end = static_cast<uint64_t>(plans.size()) +
                                (mode == kModeClustered ? static_cast<uint64_t>(inside.W()) *
                                                              static_cast<uint64_t>(inside.H())
                                                        : 0);
      if (plan_end > static_cast<uint64_t>(INT32_MAX)) {
        std::fprintf(stderr,
                     "[OpcodeGpu] FixBadPixelsList: clustered rectangles cover %llu pixels, the "
                     "kernel indexes at most %d (rectangle %u)\n",
                     static_cast<unsigned long long>(plan_end), INT32_MAX,
                     static_cast<unsigned>(n));
        return false;
      }
      const int32_t plan_base = static_cast<int32_t>(plans.size());
      if (mode == kModeClustered) {
        for (int32 v = inside.t; v < inside.b; ++v) {
          for (int32 h = inside.l; h < inside.r; ++h) {
            const dng_point pt(v, h);
            const int32_t code =
                winningSetCode(list, pt, bounds, dng_bad_pixel_list::kNoIndex, isGreen(pt, phase),
                               kOffsetSets, kOffsetSetSize);
            plans.push_back(static_cast<uint16_t>(code == kNoWinningSet ? kCodeUnrepaired : code));
          }
        }
      }
      dng_rect local = inside;
      local.t -= bounds.t;
      local.b -= bounds.t;
      local.l -= bounds.l;
      local.r -= bounds.l;
      rectangles.push_back({mode, local, plan_base});
    }
    const int32_t tile_width = computeSdkTileExtent(width);
    const int32_t tile_height = computeSdkTileExtent(height);
    for (int32_t y0 = 0; y0 < height; y0 += tile_height) {
      for (int32_t x0 = 0; x0 < width; x0 += tile_width) {
        const dng_rect tile(y0, x0, std::min(height, y0 + tile_height),
                            std::min(width, x0 + tile_width));
        TileWork work{tile.l, tile.t, tile.r, tile.b,
                      static_cast<int32_t>(items.size() / kItemFields), 0, 0};
        for (const Rectangle &rectangle : rectangles) {
          const dng_rect overlap = tile & rectangle.inside;
          if (overlap.IsEmpty()) continue;
          const int32_t w = static_cast<int32_t>(overlap.W());
          const int32_t h = static_cast<int32_t>(overlap.H());
          items.insert(items.end(),
                       {rectangle.mode, overlap.l, overlap.t, w, h, rectangle.plan_base,
                        rectangle.inside.l, rectangle.inside.t,
                        static_cast<int32_t>(rectangle.inside.W())});
          ++work.item_count;
          work.max_area = std::max(work.max_area, w * h);
        }
        if (work.item_count != 0) tiles.push_back(work);
      }
    }
  }
  if (points.empty() && tiles.empty()) return true;  // the SDK copies the image unchanged

  const auto point_buffer = uploadParameters(points, kPointFields, "points", chain);
  if (point_buffer == nullptr) return false;
  const int32_t kernel_point_count = static_cast<int32_t>(points.size() / kPointFields);

  halide_buffer_t source_view = *source.buf;
  // Source with the point fixes into `output` (a copy when there are none).
  auto run_points = [&](halide_buffer_t *output, int32_t count) {
    halide_buffer_t output_view = *output;
    ceyx::GpuSegmentRequest request =
        ceyx::stage3_segment_request("dng_opcode_bad_pixels_list_points", &output_view);
    // FixIsolatedPixel reads a 5x5, FixClusteredPixel offsets up to 2.
    request.segmented.push_back(ceyx::stage3_cfa_input(&source_view, kPointPadding, kSourceRepeat));
    request.fixed.push_back(point_buffer->raw_buffer());
    const int rc = ceyx::gpu_run_segmented(
        request, [&](const ceyx::GpuRect &tile, halide_buffer_t *const *crops) {
          return dng_opcode_bad_pixels_list_points(
              crops[1], point_buffer->raw_buffer(), count, static_cast<int32_t>(tile.x0),
              static_cast<int32_t>(tile.y0), static_cast<int32_t>(tile.x1),
              static_cast<int32_t>(tile.y1), green_parity, width, height, crops[0]);
        });
    if (rc != 0) {
      std::fprintf(stderr, "[OpcodeGpu] FixBadPixelsList points kernel failed rc=%d\n", rc);
      return false;
    }
    output->flags = output_view.flags;  // the kernel marks the view device-dirty
    return true;
  };

  halide_buffer_t *result = chain.allocate(width, height, 1);
  if (result == nullptr || !run_points(result, kernel_point_count)) return false;

  if (!tiles.empty()) {
    // The rectangle pass reads the point-pass image; `result` (a second copy
    // of it) receives the fixed tiles.
    const halide_buffer_t *point_pass = source.buf;
    if (kernel_point_count != 0) {
      halide_buffer_t *pass = chain.allocate(width, height, 1);
      if (pass == nullptr || !run_points(pass, kernel_point_count)) return false;
      point_pass = pass;
    }
    const auto item_buffer = uploadParameters(items, kItemFields, "rectangle items", chain);
    const auto plan_buffer = uploadParameters(plans, 1, "rectangle codes", chain);
    if (item_buffer == nullptr || plan_buffer == nullptr) return false;

    // One scratch output tile, reused tile after tile: kernels and copies run
    // in submission order on the one queue.
    halide_buffer_t *tile_buffer =
        chain.allocate(computeSdkTileExtent(width), computeSdkTileExtent(height), 1);
    // The padded SDK tile of the point-pass image, copied out of the image so
    // the kernel binds (tile + padding) rows of the tile's own width instead
    // of the image row stride. The whole padded tile is one binding (the
    // replay is serial over the tile), so a binding limit below
    // (256 + 8)^2 * 2 bytes still refuses the largest SDK tiles, loudly.
    halide_buffer_t *staging_buffer =
        chain.allocate(std::min(width, computeSdkTileExtent(width) + 2 * kRectanglePadding),
                       std::min(height, computeSdkTileExtent(height) + 2 * kRectanglePadding), 1);
    if (tile_buffer == nullptr || staging_buffer == nullptr) return false;
    halide_buffer_t point_pass_view = *point_pass;
    halide_buffer_t result_view = *result;
    ceyx::GpuBindingLimits limits;
    ceyx::gpu_binding_limits(&limits);  // rc repeated and checked by gpu_run_segmented
    for (const TileWork &tile : tiles) {
      const int32_t tile_w = tile.x1 - tile.x0;
      const int32_t tile_h = tile.y1 - tile.y0;
      halide_buffer_t tile_view = *tile_buffer;
      halide_dimension_t tile_dims[2] = {tile_view.dim[0], tile_view.dim[1]};
      tile_dims[0].min = tile.x0;
      tile_dims[0].extent = tile_w;
      tile_dims[1].min = tile.y0;
      tile_dims[1].extent = tile_h;
      tile_view.dim = tile_dims;

      ceyx::GpuSegmentRequest request;
      request.kernel = "dng_opcode_bad_pixels_list_rects";
      request.domain = {tile.x0, tile.y0, tile.x1, tile.y1};
      // Both granules follow the output tile's byte strides, as in
      // stage3_segment_request (whose domain starts at 0, this one at the tile).
      request.granule_x = ceyx::gpu_segment_alignment_granule(
          static_cast<int64_t>(tile_view.dim[0].stride) * tile_view.type.bytes(), limits);
      request.granule_y = ceyx::gpu_segment_alignment_granule(
          static_cast<int64_t>(tile_view.dim[1].stride) * tile_view.type.bytes(), limits);
      request.segmented.push_back(
          {&tile_view, ceyx::GpuBindingRole::kOutput, [](const ceyx::GpuRect &r) { return r; }});
      // Every output sub-tile replays the whole SDK tile: it reads the tile
      // and its rectangle padding, edge-repeated.
      const ceyx::GpuRect sdk_tile{tile.x0, tile.y0, tile.x1, tile.y1};
      const ceyx::GpuRect padded = ceyx::gpu_region_expand_cfa(sdk_tile, kRectanglePadding,
                                                               kSourceRepeat, width, height);
      halide_buffer_t staging_view = *staging_buffer;
      halide_dimension_t staging_dims[2] = {staging_view.dim[0], staging_view.dim[1]};
      staging_dims[0].min = static_cast<int32_t>(padded.x0);
      staging_dims[0].extent = static_cast<int32_t>(padded.x1 - padded.x0);
      staging_dims[1].min = static_cast<int32_t>(padded.y0);
      staging_dims[1].extent = static_cast<int32_t>(padded.y1 - padded.y0);
      staging_view.dim = staging_dims;
      const int staging_rc = halide_buffer_copy(nullptr, &point_pass_view,
                                                staging_view.device_interface, &staging_view);
      if (staging_rc != 0) {
        std::fprintf(stderr,
                     "[OpcodeGpu] FixBadPixelsList padded tile copy failed rc=%d (x %lld..%lld, y "
                     "%lld..%lld)\n",
                     staging_rc, static_cast<long long>(padded.x0),
                     static_cast<long long>(padded.x1), static_cast<long long>(padded.y0),
                     static_cast<long long>(padded.y1));
        return false;
      }
      staging_buffer->flags = staging_view.flags;
      ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kDeviceToDevice,
                              static_cast<uint64_t>(padded.x1 - padded.x0) *
                                  static_cast<uint64_t>(padded.y1 - padded.y0) * sizeof(uint16_t));
      request.segmented.push_back(
          {&staging_view, ceyx::GpuBindingRole::kInput,
           [=](const ceyx::GpuRect &) { return padded; }});
      request.fixed.push_back(item_buffer->raw_buffer());
      request.fixed.push_back(plan_buffer->raw_buffer());
      const uint64_t scratch_bytes = static_cast<uint64_t>(tile_w + 2 * kRectanglePadding) *
                                     static_cast<uint64_t>(tile_h + 2 * kRectanglePadding) *
                                     sizeof(uint16_t);
      request.internal_bytes = [=](const ceyx::GpuRect &) { return scratch_bytes; };
      const int rc = ceyx::gpu_run_segmented(
          request, [&](const ceyx::GpuRect &, halide_buffer_t *const *crops) {
            return dng_opcode_bad_pixels_list_rects(
                crops[1], item_buffer->raw_buffer(), plan_buffer->raw_buffer(), tile.item_begin,
                tile.item_count, tile.max_area, tile.x0, tile.y0, tile.x1, tile.y1, green_parity,
                width, height, crops[0]);
          });
      if (rc != 0) {
        std::fprintf(stderr,
                     "[OpcodeGpu] FixBadPixelsList rectangle kernel failed rc=%d (tile x %d..%d, "
                     "y %d..%d)\n",
                     rc, tile.x0, tile.x1, tile.y0, tile.y1);
        return false;
      }
      tile_buffer->flags = tile_view.flags;

      // The SDK's CopyArea of the tile (:1909): a device copy into the result.
      halide_dimension_t crop_dims[2] = {result_view.dim[0], result_view.dim[1]};
      crop_dims[0].min = tile.x0;
      crop_dims[0].extent = tile_w;
      crop_dims[1].min = tile.y0;
      crop_dims[1].extent = tile_h;
      halide_buffer_t crop = result_view;
      crop.dim = crop_dims;
      crop.host = nullptr;
      crop.device = 0;
      crop.device_interface = nullptr;
      crop.flags = 0;
      int copy_rc = halide_device_crop(nullptr, &result_view, &crop);
      if (copy_rc == 0) {
        copy_rc = halide_buffer_copy(nullptr, &tile_view, result_view.device_interface, &crop);
        const int release_rc = halide_device_release_crop(nullptr, &crop);
        if (copy_rc == 0) copy_rc = release_rc;
      }
      if (copy_rc != 0) {
        std::fprintf(stderr,
                     "[OpcodeGpu] FixBadPixelsList tile copy failed rc=%d (tile x %d..%d, y "
                     "%d..%d)\n",
                     copy_rc, tile.x0, tile.x1, tile.y0, tile.y1);
        return false;
      }
      ceyx::gpu_transfer_note(ceyx::GpuTransferKind::kDeviceToDevice,
                        static_cast<uint64_t>(tile_w) * static_cast<uint64_t>(tile_h) *
                            sizeof(uint16_t));
    }
  }

  DngDeviceImage next = source;
  next.buf = result;
  chain.replace(next);
  return true;
}

bool dng_opcode_gpu_fix_bad_pixels_list_device_buffer_sizes(dng_host &host, dng_opcode &opcode,
                                                            const DngDeviceImage &image,
                                                            uint32_t &chain_images,
                                                            std::vector<uint64_t> &sizes) {
  chain_images = 0;
  const dng_rect &bounds = image.bounds;
  if (bounds.IsEmpty()) return true;
  dng_bad_pixel_list list;
  uint32 phase = 0;
  if (!readBadPixelList(host, opcode, list, phase)) return false;
  // Upper bounds of the builder's buffers: every point and every rectangle
  // inside the bounds is taken to need a fix.
  const int32_t width = static_cast<int32_t>(bounds.W());
  const int32_t height = static_cast<int32_t>(bounds.H());
  const int32_t tile_width = computeSdkTileExtent(width);
  const int32_t tile_height = computeSdkTileExtent(height);
  uint64_t clustered_pixels = 0;
  uint64_t tile_items = 0;
  for (uint32 n = 0; n < list.RectCount(); ++n) {
    const dng_rect inside = list.Rect(n) & bounds;
    if (inside.IsEmpty()) continue;
    clustered_pixels += uint64_t{inside.W()} * inside.H();
    // The SDK tiles (anchored at the bounds' top-left) the rectangle overlaps.
    const int64_t columns = (inside.r - 1 - bounds.l) / tile_width - (inside.l - bounds.l) / tile_width + 1;
    const int64_t rows = (inside.b - 1 - bounds.t) / tile_height - (inside.t - bounds.t) / tile_height + 1;
    tile_items += static_cast<uint64_t>(columns * rows);
  }
  if (list.PointCount() == 0 && tile_items == 0) return true;  // the builder returns first
  sizes.push_back(sizeof(int32_t) * kPointFields * std::max<uint64_t>(1, list.PointCount()));
  chain_images = 1;  // `result`
  if (tile_items != 0) {
    if (list.PointCount() != 0) chain_images = 2;  // `pass`
    sizes.push_back(sizeof(int32_t) * kItemFields * tile_items);
    sizes.push_back(sizeof(uint16_t) * std::max<uint64_t>(1, clustered_pixels));
    // tile_buffer and staging_buffer (16-bit, one plane)
    sizes.push_back(sizeof(uint16_t) * uint64_t(tile_width) * tile_height);
    sizes.push_back(sizeof(uint16_t) *
                    uint64_t(std::min(width, tile_width + 2 * kRectanglePadding)) *
                    std::min(height, tile_height + 2 * kRectanglePadding));
    // The rectangle kernel's own `scratch` (compute_root, 16-bit, the tile
    // plus its padding read window), freed when the kernel's command buffer
    // completes: measured live at the decode peak on Metal when that release
    // lands late. ponytail: one in flight; more tiles in flight at once
    // would each hold one.
    sizes.push_back(sizeof(uint16_t) * uint64_t(tile_width + 2 * kRectanglePadding) *
                    (tile_height + 2 * kRectanglePadding));
  }
  return true;
}
