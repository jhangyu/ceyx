// decode_into.h -- INTERNAL to the pipeline layer. Not installed, not part of
// the C ABI; the exported entries are in include/ceyx_decode_into.h.
//
// The decode-into body every
// ceyx_decode_into_* entry shares, callable from the pipeline layer without
// going through an exported FFI symbol.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "dng_ffi_api.h"      // DngResult
#include "dng_pipeline.h"     // DngPipelineResult, DngParsedHeader
#include "raw_file_router.h"  // RawRoute

struct Stage4DeviceFrameConsumer;  // dng_render_params.h

namespace ceyx {

// What the one DNG header parse of a decode leaves behind: the parsed header
// (taken by the decode) and the probe's header facts (read by admission).
// Filled by the probe, empty on the other routes.
struct DngProbedHeader {
  std::shared_ptr<DngParsedHeader> parsed;
  DngPipelineResult facts;
};

// Body of ceyx_probe_output_size: metadata-only output extent on whichever
// route owns the file. Out-params are zeroed first; 0 on success.
// probed, when not null, receives the DNG route's probe result for the decode
// that follows.
int32_t probeOutputSize(const char *file_path, int32_t max_dim,
                        int32_t *out_width, int32_t *out_height,
                        DngProbedHeader *probed = nullptr);

// Phases 1-2 (route probe, extent probe, capacity refusal).
// Returns true when the caller may proceed to decodeIntoPhase3. `probed` is
// handed on to decodeIntoPhase3.
bool decodeIntoPrepare(const char *file_path, int32_t max_dim,
                       const uint8_t *dst, size_t dst_capacity,
                       int32_t output_format, RawRoute *route,
                       DngResult *result, DngProbedHeader *probed);

// Phase 3: decode into dst through the route's caller-buffer sibling, or,
// with a device-frame consumer (dst nullptr), hand the frame to it. `probed`
// is the one the matching probe filled; the DNG route decodes from it.
void decodeIntoPhase3(const char *file_path, int32_t max_dim, RawRoute route,
                      uint8_t *dst, size_t dst_capacity,
                      int32_t exif_orientation,
                      int32_t output_format, DngResult *result,
                      DngProbedHeader *probed,
                      const Stage4DeviceFrameConsumer *device_frame_consumer = nullptr);

// Body of ceyx_decode_into_buffer (rgba8, orientation 1).
DngResult *decodeIntoBuffer(const char *file_path, int32_t max_dim,
                            uint8_t *dst, size_t dst_capacity);

// Body of ceyx_decode_into_display_surface (include/ceyx_decode_into.h), in
// decode_into_display_surface.cpp.
DngResult *decodeIntoDisplaySurface(const char *file_path,
                                    int32_t exif_orientation, void *surface);

// After a failed decode-into on this thread: replaces the generic code with
// the orientation code (-402/-403) the Stage4 runner recorded, if any.
void mapStage4FailureReason(DngResult *result);

}  // namespace ceyx
