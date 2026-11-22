// GPU opcode family kernel: GainMap (OL3_GPU_DESIGN.md 3.3), byte-identical
// to the DNG SDK's dng_opcode_GainMap::ProcessArea.
//
// SDK per target pixel (dng_gain_map.cpp): x = u16 -> float, gain = base +
// step * (float) (c - start) from the interpolator segment that holds column c,
// y = Min_real32(x * gain, 1), y -> u16. The host exports {base, step} per
// (plane, row, segment) and {segment, c - start} per column with the SDK's own
// interpolator over the SDK tile grid (dng_opcode_GainMap::ExportSegments),
// so the kernel does only the per-pixel float steps, integer-emulated, and
// the SDK store (sdk_f32_exact.h): the same result on Metal, Vulkan and CPU.
// pixel=float32 (float image): x is the sample itself and y is stored unchanged.
//
// In place: src and dst are the same device image; pixels that are not
// targets of the area spec keep their value (the SDK's u16 -> float -> u16
// round trip is the identity).
#include "Halide.h"
#include "dng_halide_utils.h"
#include "dng_area_spec_expr.h"
#include "dng_opcode_planes.h"
#include "sdk_f32_exact.h"

using namespace Halide;

class DngOpcodeGainMapGenerator : public Generator<DngOpcodeGainMapGenerator> {
public:
    GeneratorParam<int> planes{"planes", 3};  // 3: x, y, c interleaved; 1: 2-D x, y
    GeneratorParam<int> pixel_range{"pixel_range", static_cast<int>(kSdkPixelRange16)};
    GeneratorParam<Type> pixel{"pixel", UInt(16)};  // uint16 | float32 (dng_opcode_planes.h)
    Input<Buffer<>> src{"src"};
    Input<Buffer<uint32_t, 1>> u16_to_f32{"u16_to_f32"};    // 65536 float bits
    Input<Buffer<int32_t, 2>> column_segment{"column_segment"};  // (x, 0) segment, (x, 1) x - start
    Input<Buffer<uint32_t, 2>> segment_gain{"segment_gain"};    // (((p * segments) + s) * 2 + {base, step}, y)
    Input<int32_t> segments{"segments"};
    Input<int32_t> top{"top"}, left{"left"}, bottom{"bottom"}, right{"right"};
    Input<int32_t> plane_begin{"plane_begin"}, plane_end{"plane_end"};
    Input<int32_t> row_pitch{"row_pitch"}, col_pitch{"col_pitch"};
    Output<Buffer<>> dst{"dst"};

    void configure() { ceyx_planes::set_layout(planes, pixel, src, dst); }

    void generate() {
        using namespace ceyx_f32;
        Var x("x"), y("y"), c("c");

        ceyx_planes::constrain_layout(src, planes);
        ceyx_planes::constrain_layout(dst, planes);
        u16_to_f32.dim(0).set_bounds(0, 65536);
        column_segment.dim(1).set_bounds(0, 2);

        ceyx_area::AreaSpecInputs area{top, left, bottom, right, plane_begin, plane_end,
                                       row_pitch, col_pitch};
        Expr plane_coordinate = ceyx_planes::plane_coordinate(planes, c);
        Expr target = ceyx_area::area_target(area, x, y, plane_coordinate);

        Expr plane = clamp(plane_coordinate - plane_begin, 0, max(plane_end - plane_begin - 1, 0));
        Expr segment = clamp(column_segment(x, 0), 0, max(segments - 1, 0));
        Expr offset = clamp(column_segment(x, 1), 0, (1 << 24) - 1);
        Expr record = clamp((plane * segments + segment) * 2, 0,
                            segment_gain.dim(0).extent() - 2);
        Expr base = segment_gain(record, y);
        Expr step = segment_gain(record + 1, y);
        Expr gain = f32_add(base, f32_mul(step, f32_from_small_uint(offset)));

        Expr value = ceyx_planes::pixel_at(src, planes, x, y, c);
        Expr scaled = f32_min_sdk(f32_mul(ceyx_planes::load_float_bits(pixel, u16_to_f32, value), gain),
                                  u32(kOne));
        ceyx_planes::define_pixel(dst, planes, x, y, c,
                                  select(target,
                                         ceyx_planes::store_float_bits(
                                             pixel, scaled, ceyx_planes::checked_pixel_range(pixel_range)),
                                         value));
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (planes == ceyx_planes::kRgbPlanes) {
            dst.bound(c, 0, ceyx_planes::kRgbPlanes).reorder(c, x, y).unroll(c);
        }
        if (get_target().has_gpu_feature()) {
            // GuardWithIf, not the default ShiftInwards: a shifted tail block
            // recomputes pixels of its neighbour, and in place it would read
            // values the neighbour already scaled (gain applied twice).
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeGainMapGenerator, dng_opcode_gainmap)
