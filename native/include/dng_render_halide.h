#pragma once

#include <cstddef>
#include <cstdint>

#include <dng_host.h>
#include <dng_negative.h>
#include <dng_render.h>

#include "dng_pipeline_config.h"
#include "ceyx_ffi_export.h"

// R2 sized decode: the output extent the Stage4 render will produce for this
// negative + renderer (honours renderer.MaximumSize()). Lets the pipeline size
// its Stage4 output buffer by OUTPUT extent before the render runs, instead of
// by input extent.
CEYX_FFI_EXPORT void dng_render_stage4_output_size(const dng_negative& negative,
                                   const dng_render& renderer,
                                   uint32_t& out_w,
                                   uint32_t& out_h);

// True when Stage 4 renders DefaultCropArea 1:1 (the unscaled kernels): the
// same scaled test render_stage4_halide_from_device_buffer dispatches by.
bool dng_render_stage4_renders_unscaled(const dng_negative& negative,
                                        const dng_render& renderer);

struct halide_buffer_t;
struct Stage4DeviceFrameConsumer;  // dng_render_params.h
struct FusedMosaicSource;          // dng_render_params.h

// Stage4 from a device-resident Stage3 buffer (interleaved RGB, uint16 or
// float32 elements as halide_buffer_t::type says, origin at the Stage3 image
// origin; DefaultCropArea is applied here). src_scale is 1 / pixel range of
// uint16 Stage3 data and 1 for float32 (the float32 kernels read it unscaled). out_rgb_ptr is the caller's destination
// of at least ceyx_output_format_byte_count(output_format, w, h) bytes.
// Returns false on any failure; there is no other route behind it.
bool render_stage4_halide_from_device_buffer(dng_host& host,
                                              dng_negative& negative,
                                              const dng_render& renderer,
                                              halide_buffer_t* stage3_device_buf,
                                              float src_scale,
                                              const PipelineConfig& config,
                                              uint8_t* out_rgb_ptr,
                                              size_t out_rgb_size,
                                              uint32_t& out_w,
                                              uint32_t& out_h,
                                              int32_t exif_orientation = 1,
                                              // A CeyxOutputFormat value
                                              // (raw_ffi_api.h). 0 = rgba8;
                                              // 1 = planar yuv420 in ONE
                                              // contiguous allocation at the
                                              // frozen plane offsets.
                                              int32_t output_format = 0,
                                              // Non-null: the frame goes to
                                              // this consumer instead of
                                              // out_rgb_ptr, which is then
                                              // ignored (dng_render_params.h).
                                              const Stage4DeviceFrameConsumer*
                                                  device_frame_consumer = nullptr,
                                              // Non-null: `stage3_device_buf`
                                              // is this source's CFA mosaic and
                                              // the fused kernel renders it
                                              // (dng_render_params.h).
                                              const FusedMosaicSource*
                                                  fused_mosaic_source = nullptr);

// Stage4 from the negative's host Stage3 image (the host-source Stage4 test
// selector): one upload of that image, then the same device runner as above.
bool render_stage4_halide_from_stage3_image(dng_host& host,
                                            dng_negative& negative,
                                            const dng_render& renderer,
                                            const PipelineConfig& config,
                                            uint8_t* out_rgb_ptr,
                                            size_t out_rgb_size,
                                            uint32_t& out_w,
                                            uint32_t& out_h,
                                            int32_t exif_orientation = 1,
                                            int32_t output_format = 0,
                                            const Stage4DeviceFrameConsumer*
                                                device_frame_consumer = nullptr);

// Idle-time prewarm of the Stage4 render kernel at one size, so the GPU
// pipeline state is built before the first real decode of that resolution.
// One identity-parameter dispatch from `source_device_buf` (a width x height
// device buffer: the CFA mosaic of `fused_mosaic_source`, or an interleaved
// RGB16 Stage 3 when it is null) into dst_rgba_ptr (width*height*4 bytes);
// the result is discarded. Same body on every backend.
void dng_render_stage4_prewarm_for_size(halide_buffer_t* source_device_buf,
                                        const FusedMosaicSource* fused_mosaic_source,
                                        int width, int height,
                                        uint8_t* dst_rgba_ptr,
                                        size_t dst_rgba_size);
