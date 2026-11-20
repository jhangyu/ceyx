// GPU opcode family kernel: FixVignetteRadial (OL3_GPU_DESIGN.md 3.2), byte for
// byte the DNG SDK's RefVignetteMask16 + RefVignette32 on a 16-bit image
// (SDK dng_reference.cpp:2228-2268, :2469-2510).
//
// SDK mask, per pixel (col, row) of the SDK image (all int64 in the SDK):
//   offH = originH + stepH * col,  offV = originV + stepV * row        (Q32)
//   th = (offH + 32768) >> 16,     tv = (offV + 32768) >> 16
//   index = min((tv*tv + 32768 + th*th) >> 16, 65536),  mask = table[index]
// Halide's Metal backend has no 64-bit integers, so the Q32 offsets are carried
// as origin = oh*2^16 + ol and step = sh*2^16 + sl (host splits; the origin
// already includes step * bounds.l, so x is the buffer column):
//   (off + 32768) >> 16 = oh + sh*x + ((ol + sl*x + 32768) >> 16)       (exact)
// and t*t is split as hi*2^16 + lo with 32-bit limbs (t < 2^17, host-checked).
// Then y = Min_real32(s * fl(mask * 2^-bits), 1) in integer binary32
// (generators/sdk_f32_exact.h), stored through the SDK's float -> uint16
// store (f32_to_u16_sdk_store).
#include "Halide.h"

#include "sdk_f32_exact.h"

using namespace Halide;
using namespace ceyx_f32;

class DngOpcodeVignetteGenerator : public Generator<DngOpcodeVignetteGenerator> {
public:
    static constexpr int kPlanes = 3;
    static constexpr int kConversionEntries = 65536;
    static constexpr int kGainTableEntries = 65537;
    static constexpr int kMaskIndexMax = 65536;  // == kGainTableEntries - 1
    static constexpr int kRoundHalf = 32768;

    Input<Buffer<uint16_t, 3>> src{"src"};  // x, y, c interleaved
    Input<Buffer<uint32_t, 1>> u16_to_f32{"u16_to_f32"};
    Input<Buffer<uint16_t, 1>> gain_table{"gain_table"};
    // Q32 origin and step, horizontal and vertical, as (high, low 16 bits).
    Input<int32_t> origin_h_hi{"origin_h_hi"};
    Input<int32_t> origin_h_lo{"origin_h_lo"};
    Input<int32_t> step_h_hi{"step_h_hi"};
    Input<int32_t> step_h_lo{"step_h_lo"};
    Input<int32_t> origin_v_hi{"origin_v_hi"};
    Input<int32_t> origin_v_lo{"origin_v_lo"};
    Input<int32_t> step_v_hi{"step_v_hi"};
    Input<int32_t> step_v_lo{"step_v_lo"};
    Input<uint32_t> norm_bits{"norm_bits"};  // float bits of 2^-tableOutputBits
    Output<Buffer<uint16_t, 3>> dst{"dst"};

    void generate() {
        Var x("x"), y("y"), c("c");

        src.dim(0).set_stride(kPlanes);
        src.dim(2).set_bounds(0, kPlanes);
        src.dim(2).set_stride(1);
        dst.dim(0).set_stride(kPlanes);
        dst.dim(2).set_bounds(0, kPlanes);
        dst.dim(2).set_stride(1);
        u16_to_f32.dim(0).set_bounds(0, kConversionEntries);
        gain_table.dim(0).set_bounds(0, kGainTableEntries);

        // t = (origin + step * pos + 32768) >> 16 and t*t as hi * 2^16 + lo.
        auto square_parts = [&](Expr pos, Expr origin_hi, Expr origin_lo, Expr step_hi, Expr step_lo,
                                Expr *hi, Expr *lo) {
            Expr carry = (cast<uint32_t>(origin_lo) + cast<uint32_t>(step_lo) * cast<uint32_t>(pos) +
                          u32(kRoundHalf)) >> 16;
            Expr t = origin_hi + step_hi * pos + cast<int32_t>(carry);
            Expr magnitude = select(t < 0, -t, t);  // < 2^17 (host-checked): all int32 below
            Expr high = magnitude / 256;
            Expr low = magnitude % 256;
            *hi = high * high;
            *lo = (2 * high * low) * 256 + low * low;
        };
        Expr hi_h, lo_h, hi_v, lo_v;
        square_parts(x, origin_h_hi, origin_h_lo, step_h_hi, step_h_lo, &hi_h, &lo_h);
        square_parts(y, origin_v_hi, origin_v_lo, step_v_hi, step_v_lo, &hi_v, &lo_v);
        Expr index = clamp(hi_h + hi_v + (lo_h + lo_v + kRoundHalf) / 65536, 0, kMaskIndexMax);

        Expr mask = cast<uint32_t>(gain_table(index));
        // fl(mask * 2^-bits) = f32_mul(mask, norm_bits), exact: norm_bits is
        // 2^-bits with 0 <= bits <= 15 (host-checked), so for mask >= 1 the
        // product only lowers the exponent field by bits and stays normal.
        // Not f32_mul: its zero/inf tests of norm_bits are loop-invariant, so
        // Halide passes them to the kernel as bool arguments, which Vulkan on
        // Mali misreads (dng_area_spec_expr.h area_plane_flag).
        Expr exponent_offset = u32(kOne) - norm_bits;  // (127 << 23) - ((127 - bits) << 23) = bits << 23
        Expr scale = select(mask == u32(0), u32(0), f32_from_small_uint(mask) - exponent_offset);
        Expr value = f32_min_sdk(f32_mul(u16_to_f32(cast<int32_t>(src(x, y, c))), scale), u32(kOne));
        dst(x, y, c) = f32_to_u16_sdk_store(value);
    }

    void schedule() {
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            dst.bound(c, 0, kPlanes)
               .reorder(c, x, y)
               .unroll(c)
               .gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);  // in place: no overlapped recompute
        }
    }
};

HALIDE_REGISTER_GENERATOR(DngOpcodeVignetteGenerator, dng_opcode_vignette)
