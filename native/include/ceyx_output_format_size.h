#pragma once

// THE destination sizing arithmetic for CeyxOutputFormat.
//
// raw_ffi_api.h declares `ceyx_output_format_byte_count` as the contract's
// sizing function and states that a consumer which open-codes the arithmetic
// instead is a DEFECT BY CONTRACT. That exported symbol lives in
// native/src/ffi/raw_ffi_api.cpp, which is NOT linked into the many test
// targets that compile the Stage-4 pipeline sources directly
// (native/cmake/tests.cmake lists src/pipeline/dng_render_halide.cpp in a
// dozen targets). So the arithmetic itself lives HERE, inline, and the
// exported entry is a one-line forward to it: one implementation, reachable
// from both the FFI surface and the pipeline internals, with no new
// translation unit to add to every target.
//
// The chroma extent comes from ceyx::yuv420::chroma_extent (the oracle), not
// from a second `(x + 1) / 2` written here — the odd-dimension case is exactly
// where a naive w/2 diverges, and one oracle means one place to be right.

#include <cstdint>

#include "ceyx_yuv420_oracle.h"

namespace ceyx {

// Plane start alignment of the yuv420 layout (raw_ffi_api.h): the largest
// minStorageBufferOffsetAlignment Vulkan permits, which also satisfies Metal,
// so every plane of a pool slot can be bound in place on every device.
inline constexpr int64_t kYuv420PlaneAlignmentBytes = 256;

// THE yuv420 layout (raw_ffi_api.h): plane i spans offset[i] ..
// offset[i] + width[i]*height[i] with row stride width[i]; byte_count is the
// whole destination. Zeroed when width or height is not positive.
struct Yuv420PlaneLayout {
    int64_t offset[3] = {};
    int32_t width[3] = {};
    int32_t height[3] = {};
    int64_t byte_count = 0;
};

inline Yuv420PlaneLayout yuv420_plane_layout(int32_t width, int32_t height) {
    Yuv420PlaneLayout layout;
    if (width <= 0 || height <= 0) return layout;
    const auto align = [](int64_t value) {
        return (value + kYuv420PlaneAlignmentBytes - 1) / kYuv420PlaneAlignmentBytes *
               kYuv420PlaneAlignmentBytes;
    };
    const int32_t chroma_width = ceyx::yuv420::chroma_extent(width);
    const int32_t chroma_height = ceyx::yuv420::chroma_extent(height);
    const int64_t chroma_bytes = static_cast<int64_t>(chroma_width) * chroma_height;
    layout.width[0] = width;
    layout.height[0] = height;
    for (int plane = 1; plane < 3; ++plane) {
        layout.width[plane] = chroma_width;
        layout.height[plane] = chroma_height;
    }
    layout.offset[1] = align(static_cast<int64_t>(width) * height);
    layout.offset[2] = align(layout.offset[1] + chroma_bytes);
    // The total is aligned too, so the last plane's GPU binding range is a
    // whole number of 256-byte units like the others.
    layout.byte_count = align(layout.offset[2] + chroma_bytes);
    return layout;
}

// Bytes a decode of width x height occupies in `output_format`
// (a CeyxOutputFormat value: 0 = rgba8, 1 = yuv420).
// Returns -1 for an unknown format or a non-positive extent — same contract as
// the exported ceyx_output_format_byte_count that forwards here.
inline int64_t output_format_byte_count(int32_t output_format, int32_t width,
                                        int32_t height) {
    if (width <= 0 || height <= 0) return -1;
    const int64_t w = static_cast<int64_t>(width);
    const int64_t h = static_cast<int64_t>(height);
    switch (output_format) {
        case 0:  // kCeyxOutputFormatRgba8
            return w * h * 4;
        case 1:  // kCeyxOutputFormatYuv420
            return yuv420_plane_layout(width, height).byte_count;
        default:
            return -1;
    }
}

}  // namespace ceyx
