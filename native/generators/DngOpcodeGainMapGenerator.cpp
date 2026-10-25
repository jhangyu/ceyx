// GPU opcode family kernel: GainMap (OL3_GPU_DESIGN.md 3.3), byte-identical
// to the DNG SDK's dng_opcode_GainMap::ProcessArea.
//
// SDK per target pixel (dng_gain_map.cpp): x = u16 -> float, gain = base +
// step * (float) (c - start) from the interpolator segment that holds column c,
// y = Min_real32(x * gain, 1), y -> u16. The host exports {base, step} per
// (plane, row, segment) and {segment, c - start} per column with the SDK's own
// interpolator over the SDK tile grid (dng_opcode_GainMap::ExportSegments),
// so the kernel does only the per-pixel float steps, integer-emulated
// (sdk_f32_exact.h): the same result on Metal, Vulkan and CPU.
//
// In place: src and dst are the same device image; pixels that are not
// targets of the area spec keep their value (the SDK's u16 -> float -> u16
// round trip is the identity).
#include "Halide.h"
#include "dng_area_spec_expr.h"
#include "sdk_f32_exact.h"

using namespace Halide;

class DngOpcodeGainMapGenerator : public Generator<DngOpcodeGainMapGenerator> {
public:
    Input<Buffer<uint16_t, 3>> src{"src"};                  // x, y, c interleaved
    Input<Buffer<uint32_t, 1>> u16_to_f32{"u16_to_f32"};    // 65536 float bits
    Input<Buffer<uint32_t, 1>> f32_to_u16_threshold{"f32_to_u16_threshold"};  // 65536 float bits
    Input<Buffer<int32_t, 2>> column_segment{"column_segment"};  // (x, 0) segment, (x, 1) x - start
    Input<Buffer<uint32_t, 2>> segment_gain{"segment_gain"};    // (((p * segments) + s) * 2 + {base, step}, y)
    Input<int32_t> segments{"segments"};
    Input<int32_t> top{"top"}, left{"left"}, bottom{"bottom"}, right{"right"};
    Input<int32_t> plane_begin{"plane_begin"}, plane_end{"plane_end"};
    Input<int32_t> row_pitch{"row_pitch"}, col_pitch{"col_pitch"};
    Output<Buffer<uint16_t, 3>> dst{"dst"};

    void generate() {
        using namespace ceyx_f32;
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(3);
        src.dim(2).set_bounds(0, 3);
        src.dim(2).set_stride(1);
        dst.dim(0).set_stride(3);
        dst.dim(2).set_bounds(0, 3);
        dst.dim(2).set_stride(1);
        u16_to_f32.dim(0).set_bounds(0, 65536);
        f32_to_u16_threshold.dim(0).set_bounds(0, 65536);
        column_segment.dim(1).set_bounds(0, 2);

        Func thresholds("thresholds");
        Var i("i");
        thresholds(i) = f32_to_u16_threshold(clamp(i, 0, 65535));

        ceyx_area::AreaSpecInputs area{top, left, bottom, right, plane_begin, plane_end,
                                       row_pitch, col_pitch, Expr(0), Expr(0)};
        Expr target = ceyx_area::area_target(area, x, y, c);

        Expr plane = clamp(c - plane_begin, 0, max(plane_end - plane_begin - 1, 0));
        Expr segment = clamp(column_segment(x, 0), 0, max(segments - 1, 0));
        Expr offset = clamp(column_segment(x, 1), 0, (1 << 24) - 1);
        Expr record = clamp((plane * segments + segment) * 2, 0,
                            segment_gain.dim(0).extent() - 2);
        Expr base = segment_gain(record, y);
        Expr step = segment_gain(record + 1, y);
        Expr gain = f32_add(base, f32_mul(step, f32_from_small_uint(offset)));

        Expr value = src(x, y, c);
        Expr scaled = f32_min_sdk(f32_mul(u16_to_f32(value), gain), u32(kOne));
        dst(x, y, c) = select(target, f32_to_u16_by_thresholds(scaled, thresholds), value);
    }

    void schedule() {
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        // ponytail: 3 planes only, like every Stage 3 kernel; a plane-count
        // generator parameter when a 1-plane opcode list (OpcodeList1) needs it.
        dst.bound(c, 0, 3).reorder(c, x, y).unroll(c);
        if (get_target().has_gpu_feature()) {
            // GuardWithIf, not the default ShiftInwards: a shifted tail block
            // recomputes pixels of its neighbour, and in place it would read
            // values the neighbour already scaled (gain applied twice).
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeGainMapGenerator, dng_opcode_gainmap)
