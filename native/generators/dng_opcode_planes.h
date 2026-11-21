#ifndef CEYX_DNG_OPCODE_PLANES_H
#define CEYX_DNG_OPCODE_PLANES_H

// Plane-count parameter shared by the opcode kernel families (MapTable /
// MapPolynomial, Delta / Scale, GainMap, FixVignetteRadial, TrimBounds).
// planes == 3: 3-D interleaved buffer (dim0 stride 3, dim2 plane stride 1).
// planes == 1: 2-D buffer (dim0 x stride 1, dim1 y), the chain layout of a
// one-plane image (scratch/phase21-shared/seam.md section 3). The host picks
// the archive (`<name>` or `<name>_p1`) from the chain image's plane count.

#include "Halide.h"
#include "sdk_f32_exact.h"

namespace ceyx_planes {

constexpr int kRgbPlanes = 3;
constexpr int kMosaicPlanes = 1;

// `pixel_range` GeneratorParam of the float-math families (RowCol, GainMap,
// Vignette): the SDK store scale of a 16-bit (65535) or widened 8-bit (255) image.
constexpr int kEightBitPixelRange = 255;

inline uint32_t checked_pixel_range(int pixel_range) {
    user_assert(pixel_range == kEightBitPixelRange ||
                pixel_range == static_cast<int>(ceyx_f32::kSdkPixelRange16))
        << "opcode kernel pixel_range must be " << kEightBitPixelRange << " or "
        << ceyx_f32::kSdkPixelRange16 << ", got " << pixel_range << "\n";
    return static_cast<uint32_t>(pixel_range);
}

inline int buffer_dimensions(int planes) {
    user_assert(planes == kRgbPlanes || planes == kMosaicPlanes)
        << "opcode kernel planes must be " << kMosaicPlanes << " or " << kRgbPlanes << ", got "
        << planes << "\n";
    return planes == kMosaicPlanes ? 2 : 3;
}

// configure(): the source and destination buffers have the plane count's dimensionality.
template<typename Source, typename Destination>
void set_dimensions(int planes, Source &source, Destination &destination) {
    source.set_dimensions(buffer_dimensions(planes));
    destination.set_dimensions(buffer_dimensions(planes));
}

// Only the strides: for a buffer whose extents are larger than the loop
// (a trim's source rectangle).
template<typename Buffer>
void constrain_strides(Buffer &buffer, int planes) {
    if (planes == kRgbPlanes) {
        buffer.dim(0).set_stride(kRgbPlanes);
        buffer.dim(2).set_stride(1);
    } else {
        buffer.dim(0).set_stride(1);
    }
}

template<typename Buffer>
void constrain_layout(Buffer &buffer, int planes) {
    constrain_strides(buffer, planes);
    if (planes == kRgbPlanes) buffer.dim(2).set_bounds(0, kRgbPlanes);
}

// Plane coordinate used by area / gain expressions: the loop variable for 3
// planes, the constant plane 0 for the 2-D one-plane buffer.
inline Halide::Expr plane_coordinate(int planes, Halide::Var c) {
    return planes == kRgbPlanes ? Halide::Expr(c) : Halide::Expr(0);
}

template<typename Buffer>
Halide::Expr pixel_at(Buffer &buffer, int planes, Halide::Expr x, Halide::Expr y,
                      Halide::Expr c, Halide::Expr dx = 0, Halide::Expr dy = 0) {
    return planes == kRgbPlanes ? Halide::Expr(buffer(x + dx, y + dy, c))
                                : Halide::Expr(buffer(x + dx, y + dy));
}

template<typename Buffer>
void define_pixel(Buffer &buffer, int planes, Halide::Var x, Halide::Var y, Halide::Var c,
                  Halide::Expr value) {
    if (planes == kRgbPlanes) {
        buffer(x, y, c) = value;
    } else {
        buffer(x, y) = value;
    }
}

}  // namespace ceyx_planes

#endif  // CEYX_DNG_OPCODE_PLANES_H
