#ifndef CEYX_SDK_F32_EXACT_H
#define CEYX_SDK_F32_EXACT_H

// The DNG SDK's 32-bit float arithmetic, bit for bit, in 32-bit integer Halide
// expressions on IEEE binary32 bit patterns (Expr of type uint32).
//
// The SDK is built with -ffp-contract=off (cmake/pipeline.cmake), so each of
// its float operations is one IEEE operation rounded to nearest even.
// Every helper below except f32_to_u16_sdk_store computes that operation with
// 32-bit integer arithmetic on the bit pattern, which has one result on Metal,
// Vulkan and CPU. f32_to_u16_sdk_store is not integer-emulated: it is native
// f32 under Halide::strict_float (on Vulkan the runtime fork adds
// NoContraction, ceyx_spirv_strict_float.h). Only 32-bit integers are used:
// Halide's Metal backend has no 64-bit integers.
//
// Semantics (all round to nearest, ties to even; subnormals kept, never
// flushed; infinities and NaN as IEEE; every NaN result is 0x7FC00000, which
// is exact wherever the SDK step only compares or converts the result; a step
// whose float output is the image keeps NaN payloads with f32_propagate_nan):
//   f32_add, f32_sub, f32_mul      one IEEE operation
//   f32_propagate_nan              the reference CPU's NaN operand choice
//   f32_lt, f32_gt                 IEEE ordered comparison (false with NaN)
//   f32_min_sdk, f32_max_sdk,
//   f32_pin_sdk                    Min_real32 / Max_real32 / Pin_real32 of
//                                  SDK dng_utils.h (comparison then select)
//   f32_pin_overrange              Pin_Overrange of SDK dng_utils.h
//   f32_from_small_uint            exact conversion of an integer < 2^24
//   f32_to_u16_sdk_store(_range)   the SDK's float -> integer pixel store, in
//                                  strict native float (see there)
// The uint16 -> float conversion of the SDK pixel buffers is a table lookup
// (table built on the host by the SDK's own routine, dng_opcode_gpu.h):
//   u16 -> float bits: table(u)

#include <cstring>

#include "Halide.h"
#include "../include/dng_pixel_range.h"

namespace ceyx_f32 {

using Halide::Expr;
using Halide::cast;
using Halide::select;

constexpr uint32_t kSignBit = 0x80000000u;
constexpr uint32_t kMagnitudeMask = 0x7FFFFFFFu;
constexpr uint32_t kInfinity = 0x7F800000u;
constexpr uint32_t kQuietNaN = 0x7FC00000u;
constexpr uint32_t kQuietBit = 0x00400000u;  // set: quiet NaN, clear: signalling NaN
constexpr uint32_t kOne = 0x3F800000u;
constexpr uint32_t kHalf = 0x3F000000u;
constexpr uint32_t kMantissaMask = 0x007FFFFFu;
constexpr uint32_t kImplicitBit = 0x00800000u;
constexpr int kExponentBias = 127;
constexpr int kMaxBiasedExponent = 255;

inline Expr u32(uint32_t v) { return Halide::Internal::UIntImm::make(Halide::UInt(32), v); }

// Count of leading zero bits of a uint32 (32 for zero), by halving; avoids
// relying on a backend intrinsic.
inline Expr clz32(Expr x) {
    x = cast<uint32_t>(x);
    Expr n = cast<int32_t>(0);
    const int steps[5] = {16, 8, 4, 2, 1};
    for (int s : steps) {
        Expr empty = (x >> (32 - s)) == u32(0);
        n = select(empty, n + s, n);
        x = select(empty, x << s, x);
    }
    return select(x == u32(0), n + 1, n);
}

inline Expr f32_is_nan(Expr a) { return (a & u32(kMagnitudeMask)) > u32(kInfinity); }
inline Expr f32_is_inf(Expr a) { return (a & u32(kMagnitudeMask)) == u32(kInfinity); }
inline Expr f32_is_zero(Expr a) { return (a & u32(kMagnitudeMask)) == u32(0); }

// Total-order key of a non-NaN pattern: larger key = larger value, except that
// +0 and -0 get different keys (callers treat the both-zero case).
inline Expr order_key(Expr a) {
    return select((a & u32(kSignBit)) != u32(0), ~a, a | u32(kSignBit));
}

inline Expr f32_lt(Expr a, Expr b) {
    return !f32_is_nan(a) && !f32_is_nan(b) && !(f32_is_zero(a) && f32_is_zero(b)) && order_key(a) < order_key(b);
}
inline Expr f32_gt(Expr a, Expr b) { return f32_lt(b, a); }

// SDK dng_utils.h: Min_real32(x, y) = x < y ? x : y; Max_real32(x, y) = x > y ? x : y;
// Pin_real32(min, x, max) = Max_real32(min, Min_real32(x, max)).
inline Expr f32_min_sdk(Expr x, Expr y) { return select(f32_lt(x, y), x, y); }
inline Expr f32_max_sdk(Expr x, Expr y) { return select(f32_gt(x, y), x, y); }
inline Expr f32_pin_sdk(Expr lo, Expr x, Expr hi) { return f32_max_sdk(lo, f32_min_sdk(x, hi)); }

// SDK dng_utils.h Pin_Overrange: x in (0, 1] stays; x > 0.5 (so > 1 or +inf)
// becomes 1; everything else (zeros, negatives, NaN) becomes 0.
inline Expr f32_pin_overrange(Expr x) {
    Expr in_range = f32_gt(x, u32(0)) && !f32_gt(x, u32(kOne));
    return select(in_range, x, f32_gt(x, u32(kHalf)), u32(kOne), u32(0));
}

// Rounds and packs sign | value where value = m * 2^(e - 127 - 23) plus the
// fraction below m described by round bit r (worth half an ulp of m) and
// sticky s (anything below). m has its leading bit at bit 23, or m < 2^23 with
// e == 1 (an exact subnormal). e is the biased exponent, any int32.
inline Expr pack_rounded(Expr sign, Expr e, Expr m, Expr r, Expr s) {
    // Below the normal range: shift right into the subnormal position,
    // collecting the shifted-out bits into round and sticky.
    Expr shift = Halide::clamp(1 - e, 0, 31);
    Expr extended = (m << 2) | (r << 1) | s;  // 26 bits
    Expr shifted = extended >> cast<uint32_t>(shift);
    Expr lost = (extended & ((u32(1) << cast<uint32_t>(shift)) - u32(1))) != u32(0);
    Expr sub = e < 1;
    Expr m2 = select(sub, shifted >> 2, m);
    Expr r2 = select(sub, (shifted >> 1) & u32(1), r);
    Expr s2 = select(sub, (shifted & u32(1)) | select(lost, u32(1), u32(0)), s);
    Expr e2 = select(sub, 1, e);
    Expr increment = r2 & (s2 | (m2 & u32(1)));
    // (e2 - 1) << 23 plus m2 adds the implicit bit into the exponent field
    // when m2 has it, and leaves exponent 0 for a subnormal m2 < 2^23. A
    // rounding carry moves into the exponent naturally.
    Expr magnitude = (cast<uint32_t>(e2 - 1) << 23) + m2 + increment;
    Expr overflow = e >= kMaxBiasedExponent || magnitude >= u32(kInfinity);
    return sign | select(overflow, u32(kInfinity), magnitude);
}

// Biased exponent and 24-bit significand (leading bit at bit 23) of a finite,
// non-zero pattern; subnormals are normalized with a smaller exponent.
struct Unpacked {
    Expr e;  // int32, may be < 1 for a normalized subnormal
    Expr m;  // uint32
};
inline Unpacked unpack_normalized(Expr a) {
    Expr field = cast<int32_t>((a >> 23) & u32(0xFF));
    Expr frac = a & u32(kMantissaMask);
    Expr m = select(field == 0, frac, frac | u32(kImplicitBit));
    Expr shift = Halide::max(clz32(m) - 8, 0);
    return {select(field == 0, 1, field) - shift, m << cast<uint32_t>(shift)};
}

inline Expr f32_mul(Expr a, Expr b) {
    a = cast<uint32_t>(a);
    b = cast<uint32_t>(b);
    Expr sign = (a ^ b) & u32(kSignBit);
    Unpacked x = unpack_normalized(a), y = unpack_normalized(b);
    // 24 x 24 -> 48-bit product from 12-bit limbs: P = high * 2^24 + low.
    Expr ah = x.m >> 12, al = x.m & u32(0xFFF);
    Expr bh = y.m >> 12, bl = y.m & u32(0xFFF);
    Expr mid = ah * bl + al * bh;                           // < 2^25
    Expr t = al * bl + ((mid & u32(0xFFF)) << 12);          // < 2^25
    Expr low = t & u32(0xFFFFFF);
    Expr high = ah * bh + (mid >> 12) + (t >> 24);          // < 2^24
    Expr top = high >= u32(kImplicitBit);                   // product >= 2^47
    Expr m = select(top, high, (high << 1) | (low >> 23));
    Expr r = select(top, (low >> 23) & u32(1), (low >> 22) & u32(1));
    Expr s = select(top, select((low & u32(0x7FFFFF)) != u32(0), u32(1), u32(0)),
                    select((low & u32(0x3FFFFF)) != u32(0), u32(1), u32(0)));
    Expr e = x.e + y.e - kExponentBias + select(top, 1, 0);
    Expr finite = pack_rounded(sign, e, m, r, s);
    Expr nan = f32_is_nan(a) || f32_is_nan(b) || (f32_is_inf(a) && f32_is_zero(b)) || (f32_is_zero(a) && f32_is_inf(b));
    return select(nan, u32(kQuietNaN),
                  f32_is_inf(a) || f32_is_inf(b), sign | u32(kInfinity),
                  f32_is_zero(a) || f32_is_zero(b), sign,
                  finite);
}

inline Expr f32_add(Expr a, Expr b) {
    a = cast<uint32_t>(a);
    b = cast<uint32_t>(b);
    // x = operand of larger magnitude.
    Expr swap = (b & u32(kMagnitudeMask)) > (a & u32(kMagnitudeMask));
    Expr x = select(swap, b, a), y = select(swap, a, b);
    Expr sign = x & u32(kSignBit);
    Expr subtract = ((x ^ y) & u32(kSignBit)) != u32(0);
    Expr ex_field = cast<int32_t>((x >> 23) & u32(0xFF));
    Expr ey_field = cast<int32_t>((y >> 23) & u32(0xFF));
    Expr ex = Halide::max(ex_field, 1), ey = Halide::max(ey_field, 1);
    // Significands with three extra low bits (guard, round, sticky).
    Expr mx = select(ex_field == 0, x & u32(kMantissaMask), (x & u32(kMantissaMask)) | u32(kImplicitBit)) << 3;
    Expr my = select(ey_field == 0, y & u32(kMantissaMask), (y & u32(kMantissaMask)) | u32(kImplicitBit)) << 3;
    Expr d = Halide::min(ex - ey, 31);
    Expr my_shifted = (my >> cast<uint32_t>(d)) |
                      select((my & ((u32(1) << cast<uint32_t>(d)) - u32(1))) != u32(0), u32(1), u32(0));
    Expr sum = select(subtract, mx - my_shifted, mx + my_shifted);  // < 2^28
    // Same sign: a carry out of bit 26 shifts right by one, keeping sticky.
    Expr carry = sum >= (u32(1) << 27);
    Expr sum1 = select(carry, (sum >> 1) | (sum & u32(1)), sum);
    Expr e1 = select(carry, ex + 1, ex);
    // Different sign: shift left until bit 26 leads, but not below exponent 1
    // (the result is then an exact subnormal).
    Expr lead_shift = Halide::max(clz32(sum1) - 5, 0);
    Expr shift = Halide::min(lead_shift, e1 - 1);
    Expr norm = sum1 << cast<uint32_t>(shift);
    Expr e2 = e1 - shift;
    Expr m = norm >> 3;
    Expr r = (norm >> 2) & u32(1);
    Expr s = select((norm & u32(3)) != u32(0), u32(1), u32(0));
    Expr finite = pack_rounded(sign, e2, m, r, s);
    Expr nan = f32_is_nan(a) || f32_is_nan(b) || (f32_is_inf(a) && f32_is_inf(b) && ((a ^ b) & u32(kSignBit)) != u32(0));
    return select(nan, u32(kQuietNaN),
                  f32_is_inf(x), x,
                  f32_is_zero(a) && f32_is_zero(b), a & b,   // -0 + -0 = -0, otherwise +0
                  f32_is_zero(y), x,
                  sum == u32(0), u32(0),             // x + (-x) = +0
                  finite);
}

inline Expr f32_sub(Expr a, Expr b) { return f32_add(a, cast<uint32_t>(b) ^ u32(kSignBit)); }

// The NaN result of a binary operation `a op b` on the SDK reference CPU
// (arm64, FPCR.DN = 0, Arm ARM FPProcessNaNs): a signalling NaN operand wins,
// first a then b, then a quiet NaN operand, first a then b; the chosen NaN is
// returned quieted with its sign and payload (no sign flip for subtraction).
// `result` (the operation without NaN operands) is returned otherwise; an
// invalid operation on non-NaN operands gives f32_add / f32_mul's 0x7FC00000,
// the arm64 default NaN. x86 SSE differs when both operands are NaN and only
// b is signalling (it returns a, quieted) and uses 0xFFC00000 as default NaN.
inline Expr f32_is_signalling_nan(Expr a) { return f32_is_nan(a) && (a & u32(kQuietBit)) == u32(0); }
inline Expr f32_propagate_nan(Expr a, Expr b, Expr result) {
    a = cast<uint32_t>(a);
    b = cast<uint32_t>(b);
    return select(f32_is_signalling_nan(a), a | u32(kQuietBit),
                  f32_is_signalling_nan(b), b | u32(kQuietBit),
                  f32_is_nan(a), a,
                  f32_is_nan(b), b,
                  result);
}

// Exact float of an integer 0 <= n < 2^24.
inline Expr f32_from_small_uint(Expr n) {
    n = cast<uint32_t>(n);
    Expr top_bit = 31 - clz32(n);
    Expr m = n << cast<uint32_t>(23 - top_bit);
    Expr bits = (cast<uint32_t>(top_bit + kExponentBias) << 23) | (m & u32(kMantissaMask));
    return select(n == u32(0), u32(0), bits);
}

constexpr float kSdkStoreRoundingOffset = 0.5f;

// SDK float -> integer pixel store of float bits y into an image of pixel
// range `pixel_range` (dng_reference.cpp RefCopyAreaR32_16 / RefCopyAreaR32_8,
// dng_sdk built with -ffp-contract=off):
// (uint) (Pin_Overrange (y) * (real32) pixel_range + 0.5f) -- one rounded f32
// multiply, one rounded f32 add, each kept by strict_float (the Vulkan runtime
// fork decorates them NoContraction, ceyx_spirv_strict_float.h), then a
// truncating conversion of a value in [0.5, pixel_range + 0.5]. The result is
// held in uint16 storage (an 8-bit image is widened, pixel_range 255). Every
// f32 -> integer store of an SDK step goes through here.
// y is bound to a Let first, so strict_float wraps only a Variable: wrapped
// around an unbound integer-emulated DAG (the opcode kernels' values), the
// strict-float lowering expanded the shared DAG and the AOT generators grew
// past 100 GiB (docs/logs/2026-11-20/mainmerge/PANIC/ROOT_CAUSE.md).
inline Expr f32_to_u16_sdk_store_range(Expr y, uint32_t pixel_range) {
    std::string input_name = Halide::Internal::unique_name('s');
    Expr input = Halide::Internal::Variable::make(Halide::UInt(32), input_name);
    Expr pinned = Halide::reinterpret(Halide::Float(32), f32_pin_overrange(input));
    Expr scaled = Halide::strict_float(pinned * static_cast<float>(pixel_range));
    Expr rounded = Halide::strict_float(scaled + kSdkStoreRoundingOffset);
    return Halide::Internal::Let::make(input_name, cast<uint32_t>(y), cast<uint16_t>(cast<uint32_t>(rounded)));
}

// The 16-bit store (pixel range 65535).
inline Expr f32_to_u16_sdk_store(Expr y) {
    return f32_to_u16_sdk_store_range(y, kSdkPixelRange16);
}

// Float bits of the SDK's load scale 1.0f / (real32) pixel_range
// (dng_reference.cpp RefCopyArea16_R32 / RefCopyArea8_R32), one IEEE division
// on the generator host.
inline uint32_t sdk_inverse_pixel_range_bits(uint32_t pixel_range) {
    const float inverse = 1.0f / static_cast<float>(pixel_range);
    uint32_t bits = 0;
    std::memcpy(&bits, &inverse, sizeof(bits));
    return bits;
}

}  // namespace ceyx_f32

#endif  // CEYX_SDK_F32_EXACT_H
