#ifndef CEYX_SDK_F64_EXACT_H
#define CEYX_SDK_F64_EXACT_H

// The DNG SDK's 64-bit float (real64) arithmetic, bit for bit, in 32-bit
// integer Halide expressions on IEEE binary64 bit patterns held as two uint32
// words (F64::hi = sign, exponent and top 20 fraction bits; F64::lo = low 32
// fraction bits).
//
// Why integers: same reason as sdk_f32_exact.h (SDK built with
// -ffp-contract=off, Vulkan drops strict_float). GPU backends have no
// reliable binary64 at all, and Halide's Metal backend has no 64-bit
// integers, so only 32-bit integer operations are used. Every variable shift
// amount stays in [0, 31] (larger shifts are undefined on Metal and Vulkan).
//
// Semantics (round to nearest, ties to even; subnormals kept, never flushed;
// infinities as IEEE; every NaN result is the default NaN 0x7FF8000000000000
// -- the SDK never observes a NaN payload):
//   add, sub, mul, div, sqrt     one IEEE operation
//   lt                           IEEE ordered a < b (false with NaN, -0 == +0)
//   min_sdk                      Min_real64 of SDK dng_utils.h (x < y ? x : y)
//   floor                        IEEE floor (returns binary64)
//   from_f32                     exact float -> double
//   to_f32                       double -> float, rounded to nearest even
//   from_i32                     exact int32 -> double (argument: int32 bits)
//   to_i32                       C (int32) cast: truncation toward zero; out
//                                of range saturates and NaN gives 0 (AArch64
//                                fcvtzs, the CPU the SDK reference runs on)
//
// The algorithm is written once over an integer back end `Ops`: HalideOps
// (Halide Expr, for generators) and a host back end with uint32_t (used by
// the host-side bit-exactness check, which runs this exact source). Values
// used repeatedly are bound with `bind` (Halide Let), so expression size grows
// linearly with the number of operations. A generator calls
// `ceyx_f64::Builder b; ... b.wrap(expr)` on each final Expr it uses.
//
// Compile time (measured with Halide 21, Metal target): Halide lowering is
// super-linear in the length of one Let chain (one mul + add is ~200 Lets;
// 4 / 8 / 16 in one Func took 0.9 / 2.3 / 10.2 s). Keep one
// Builder per Func of at most a few operations and stage longer computations
// through Tuple Funcs computed at the consumer's innermost (GPU thread) loop:
// 32 staged mul + add compile in 9 s, linear in length. Schedule the
// consuming Func with never_partition_all(): loop partitioning tries to prove
// every select condition and costs several seconds per Func otherwise.
//
// Formats follow Berkeley SoftFloat 3e: `round_pack(sign, exp, sig)` takes a
// significand with its leading bit at bit 62 and 10 rounding bits below the
// result's last bit, and `exp` one less than the biased exponent.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "Halide.h"

namespace ceyx_f64 {

template <class Ops>
class SoftF64 {
public:
    using U = typename Ops::U;
    using B = typename Ops::B;
    struct F64 { U hi, lo; };

    Ops ops;

    F64 add(F64 a, F64 b) {
        a = bind(a);
        b = bind(b);
        // x = operand of larger magnitude.
        B swap = ops.bind_bool(lt64({a.hi & k(kMagnitudeHi), a.lo}, {b.hi & k(kMagnitudeHi), b.lo}));
        F64 x = bind(sel(swap, b, a)), y = bind(sel(swap, a, b));
        U sign = x.hi & k(kSignHi);
        B subtract = ops.bind_bool(((x.hi ^ y.hi) & k(kSignHi)) != k(0));
        U ex_field = exponent_field(x), ey_field = exponent_field(y);
        U ex = bind(sel(ex_field == k(0), k(1), ex_field));
        U ey = sel(ey_field == k(0), k(1), ey_field);
        // Significands with the leading bit at bit 55 (three guard bits).
        F64 mx = shl64_const(significand(x, ex_field), 3);
        F64 my = shl64_const(significand(y, ey_field), 3);
        F64 my_shifted = shr64_jam(my, ex - ey);
        F64 sum = bind(sel(subtract, sub64(mx, my_shifted), add64(mx, my_shifted)));
        // Same sign: a carry out of bit 55 shifts right by one, keeping sticky.
        B carry = ops.bind_bool(sum.hi >= k(1u << 24));
        F64 sum1 = bind(sel(carry, F64{sum.hi >> k(1), (sum.lo >> k(1)) | (sum.hi << k(31)) | (sum.lo & k(1))}, sum));
        U e1 = bind(sel(carry, ex + k(1), ex));
        // Different sign: shift left until bit 55 leads, but not below
        // exponent 1 (the result is then an exact subnormal).
        U lz = clz64(sum1);
        U lead_shift = sel(lz > k(8), lz - k(8), k(0));
        U shift = bind(sel(lead_shift < e1 - k(1), lead_shift, e1 - k(1)));
        F64 norm = shl64(sum1, shift);
        F64 finite = round_pack(sign, e1 - shift - k(1), shl64_const(norm, 7));
        B nan = is_nan(a) || is_nan(b) || (is_inf(a) && is_inf(b) && ((a.hi ^ b.hi) & k(kSignHi)) != k(0));
        F64 both_zero{a.hi & b.hi, k(0)};  // -0 + -0 = -0, otherwise +0
        return bind(sel(nan, default_nan(),
                        sel(is_inf(x), x,
                            sel(is_zero(a) && is_zero(b), both_zero,
                                sel(is_zero(y), x,
                                    sel(is_zero64(sum), F64{k(0), k(0)}, finite))))));
    }

    F64 sub(F64 a, F64 b) { return add(a, F64{b.hi ^ k(kSignHi), b.lo}); }

    F64 mul(F64 a, F64 b) {
        a = bind(a);
        b = bind(b);
        U sign = (a.hi ^ b.hi) & k(kSignHi);
        Normalized x = normalize(a), y = normalize(b);
        // Leading bits at 62 and 63; the product's top 64 bits lead at 61 or 62.
        F64 sa = shl64_const(x.m, 10), sb = shl64_const(y.m, 11);
        F64 z = bind(mul64_high_jam(sa, sb));
        B low = ops.bind_bool(z.hi < k(1u << 30));
        F64 z1 = sel(low, shl64_const(z, 1), z);
        U e = x.e + y.e - k(0x3FF) - sel(low, k(1), k(0));
        F64 finite = round_pack(sign, e, z1);
        B nan = is_nan(a) || is_nan(b) || (is_inf(a) && is_zero(b)) || (is_zero(a) && is_inf(b));
        return bind(sel(nan, default_nan(),
                        sel(is_inf(a) || is_inf(b), F64{sign | k(kInfinityHi), k(0)},
                            sel(is_zero(a) || is_zero(b), F64{sign, k(0)}, finite))));
    }

    F64 div(F64 a, F64 b) {
        a = bind(a);
        b = bind(b);
        U sign = (a.hi ^ b.hi) & k(kSignHi);
        Normalized x = normalize(a), y = normalize(b);
        // Restoring division: r0 in [mB, 2 mB), 54 quotient bits.
        B less = ops.bind_bool(lt64(x.m, y.m));
        F64 r = bind(sel(less, shl64_const(x.m, 1), x.m));
        F64 q{k(0), k(0)};
        for (int i = 0; i < kQuotientBits; ++i) {
            B ge = ops.bind_bool(!lt64(r, y.m));
            F64 rest = sel(ge, sub64(r, y.m), r);
            r = bind(shl64_const(rest, 1));
            q = bind(F64{(q.hi << k(1)) | (q.lo >> k(31)), (q.lo << k(1)) | sel(ge, k(1), k(0))});
        }
        F64 sig = shl64_const(q, 9);
        sig.lo = sig.lo | sel(is_zero64(r), k(0), k(1));
        U e = x.e - y.e + k(0x3FE) - sel(less, k(1), k(0));
        F64 finite = round_pack(sign, e, sig);
        B nan = is_nan(a) || is_nan(b) || (is_inf(a) && is_inf(b)) || (is_zero(a) && is_zero(b));
        return bind(sel(nan, default_nan(),
                        sel(is_inf(a) || is_zero(b), F64{sign | k(kInfinityHi), k(0)},
                            sel(is_zero(a) || is_inf(b), F64{sign, k(0)}, finite))));
    }

    F64 sqrt(F64 a) {
        a = bind(a);
        Normalized x = normalize(a);
        // Make the unbiased exponent even: e even means (e - 1075) odd.
        B even = ops.bind_bool((x.e & k(1)) == k(0));
        F64 m = bind(sel(even, shl64_const(x.m, 1), x.m));  // < 2^54
        U e2 = sel(even, x.e - k(1), x.e);
        // Digit-by-digit root of m * 2^54: 27 bit pairs of m, then 27 zero pairs.
        F64 r{k(0), k(0)}, q{k(0), k(0)};
        for (int i = 0; i < kQuotientBits; ++i) {
            U pair = k(0);
            if (i < kQuotientBits / 2) {
                int top = 53 - 2 * i;  // bits top, top - 1 of m; top is odd, so a pair never straddles the words
                pair = (top >= 33 ? (m.hi >> k(top - 1 - 32)) : (m.lo >> k(top - 1))) & k(3);
            }
            F64 r4{(r.hi << k(2)) | (r.lo >> k(30)), (r.lo << k(2)) | pair};
            F64 t{(q.hi << k(2)) | (q.lo >> k(30)), (q.lo << k(2)) | k(1)};
            r4 = bind(r4);
            t = bind(t);
            B ge = ops.bind_bool(!lt64(r4, t));
            r = bind(sel(ge, sub64(r4, t), r4));
            q = bind(F64{(q.hi << k(1)) | (q.lo >> k(31)), (q.lo << k(1)) | sel(ge, k(1), k(0))});
        }
        F64 sig = shl64_const(q, 9);
        sig.lo = sig.lo | sel(is_zero64(r), k(0), k(1));
        // e2 + 1021 is even and positive (e2 >= -51).
        F64 finite = round_pack(k(0), (e2 + k(1021)) >> k(1), sig);
        B negative = (a.hi & k(kSignHi)) != k(0);
        return bind(sel(is_nan(a) || (negative && !is_zero(a)), default_nan(),
                        sel(is_zero(a) || is_inf(a), a, finite)));
    }

    B lt(F64 a, F64 b) {
        a = bind(a);
        b = bind(b);
        return !is_nan(a) && !is_nan(b) && !(is_zero(a) && is_zero(b)) && lt64(order_key(a), order_key(b));
    }

    F64 min_sdk(F64 x, F64 y) {
        x = bind(x);
        y = bind(y);
        return sel(lt(x, y), x, y);
    }

    F64 floor(F64 a) {
        a = bind(a);
        U field = exponent_field(a);
        B negative = ops.bind_bool((a.hi & k(kSignHi)) != k(0));
        // Fraction bits below the binary point: 1075 - field, for field in [1023, 1074].
        U nfrac = bind(k(1075) - field);
        F64 mask = bind(sub64(shl64(F64{k(0), k(1)}, sel(nfrac < k(64), nfrac, k(0))), F64{k(0), k(1)}));
        B has_fraction = !is_zero64({a.hi & mask.hi, a.lo & mask.lo});
        F64 truncated{a.hi & ~mask.hi, a.lo & ~mask.lo};
        F64 down = add64(truncated, add64(mask, F64{k(0), k(1)}));  // one unit up in magnitude
        F64 in_range = sel(negative && has_fraction, down, truncated);
        F64 below_one = sel(negative && !is_zero(a), F64{k(kMinusOneHi), k(0)}, F64{a.hi & k(kSignHi), k(0)});
        return bind(sel(is_nan(a), default_nan(),
                        sel(field >= k(1075), a,
                            sel(field < k(1023), below_one, in_range))));
    }

    F64 from_f32(U f) {
        f = ops.bind(f);
        U sign = f & k(0x80000000u);
        U field = (f >> k(23)) & k(0xFF);
        U frac = f & k(0x007FFFFFu);
        // Subnormal float: normalize (leading bit to bit 23).
        U lz = clz32(frac);
        U shift = bind(sel(field == k(0) && lz > k(8), lz - k(8), k(0)));
        U frac_n = (frac << shift) & k(0x007FFFFFu);
        U e = sel(field == k(0), k(1) - shift, field) + k(1023 - 127);
        F64 normal{sign | (e << k(20)) | (frac_n >> k(3)), frac_n << k(29)};
        return bind(sel(field == k(0xFF) && frac != k(0), default_nan(),
                        sel(field == k(0xFF), F64{sign | k(kInfinityHi), k(0)},
                            sel(field == k(0) && frac == k(0), F64{sign, k(0)}, normal))));
    }

    U to_f32(F64 a) {
        a = bind(a);
        U sign = a.hi & k(kSignHi);
        U field = exponent_field(a);
        // 30-bit fraction with sticky (SoftFloat shortShiftRightJam64(frac, 22)).
        U frac30 = ((a.hi & k(kFractionHi)) << k(10)) | (a.lo >> k(22)) |
                   sel((a.lo & k(0x3FFFFFu)) != k(0), k(1), k(0));
        frac30 = bind(frac30);
        // SoftFloat roundPackToF32(sign, field - 0x381, frac30 | 0x40000000).
        U e = bind(field - k(0x381));
        U sig = bind(frac30 | k(0x40000000u));
        B neg = ops.bind_bool(slt(e, k(0)));
        U dist = bind(k(0) - e);
        U jammed = sel(dist < k(31),
                       (sig >> (dist & k(31))) | sel((sig << ((k(0) - dist) & k(31))) != k(0) && dist != k(0), k(1), k(0)),
                       sel(sig != k(0), k(1), k(0)));
        U sig1 = bind(sel(neg, jammed, sig));
        U e1 = sel(neg, k(0), e);
        B overflow = !neg && (slt(k(0xFD), e) || (e == k(0xFD) && sig1 + k(0x40) >= k(0x80000000u)));
        U round_bits = sig1 & k(0x7F);
        U sig2 = (sig1 + k(0x40)) >> k(7);
        sig2 = bind(sel(round_bits == k(0x40), sig2 & ~k(1), sig2));
        U e2 = sel(sig2 == k(0), k(0), e1);
        U finite = sign + (e2 << k(23)) + sig2;
        return ops.bind(sel(field == k(0x7FF) && !is_zero64({a.hi & k(kFractionHi), a.lo}), k(0x7FC00000u),
                            sel(field == k(0x7FF), sign | k(0x7F800000u),
                                sel(field == k(0) && frac30 == k(0), sign,
                                    sel(overflow, sign | k(0x7F800000u), finite)))));
    }

    F64 from_i32(U i) {
        i = ops.bind(i);
        U sign = i & k(0x80000000u);
        U mag = bind(sel(sign != k(0), k(0) - i, i));
        U lz = bind(clz32(mag));
        F64 m = shl64(F64{k(0), mag}, k(21) + lz);  // leading bit to bit 52
        U field = k(1023 + 31) - lz;
        F64 bits{sign | (field << k(20)) | (m.hi & k(kFractionHi)), m.lo};
        return bind(sel(mag == k(0), F64{k(0), k(0)}, bits));
    }

    U to_i32(F64 a) {
        a = bind(a);
        U field = bind(exponent_field(a));
        B negative = (a.hi & k(kSignHi)) != k(0);
        // |a| in [1, 2^31): integer part = significand >> (1075 - field), shift in [22, 52].
        F64 m{(a.hi & k(kFractionHi)) | k(kImplicitHi), a.lo};
        U shift = sel(field >= k(1023) && field < k(1023 + 31), k(1075) - field, k(52));
        U mag = shr64(m, shift).lo;
        U value = bind(sel(negative, k(0) - mag, mag));
        return ops.bind(sel(is_nan(a), k(0),
                            sel(field < k(1023), k(0),
                                sel(field >= k(1023 + 31), sel(negative, k(0x80000000u), k(0x7FFFFFFFu)),
                                    value))));
    }

    F64 bind(F64 v) { return {ops.bind(v.hi), ops.bind(v.lo)}; }

private:
    static constexpr uint32_t kSignHi = 0x80000000u;
    static constexpr uint32_t kMagnitudeHi = 0x7FFFFFFFu;
    static constexpr uint32_t kInfinityHi = 0x7FF00000u;
    static constexpr uint32_t kDefaultNaNHi = 0x7FF80000u;
    static constexpr uint32_t kFractionHi = 0x000FFFFFu;
    static constexpr uint32_t kImplicitHi = 0x00100000u;
    static constexpr uint32_t kMinusOneHi = 0xBFF00000u;
    static constexpr int kQuotientBits = 54;  // 53 result bits + 1 round bit

    struct Normalized {
        U e;    // biased exponent (two's complement, < 1 for a subnormal input)
        F64 m;  // significand, leading bit at bit 52
    };

    U k(uint32_t v) { return ops.k(v); }
    U bind(U v) { return ops.bind(v); }
    U sel(B c, U a, U b) { return ops.sel(c, a, b); }
    F64 sel(B c, F64 a, F64 b) { return {ops.sel(c, a.hi, b.hi), ops.sel(c, a.lo, b.lo)}; }

    // Signed (two's complement) a < b.
    B slt(U a, U b) { return (a ^ k(0x80000000u)) < (b ^ k(0x80000000u)); }

    B lt64(F64 a, F64 b) { return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo); }
    B is_zero64(F64 a) { return (a.hi | a.lo) == k(0); }

    F64 add64(F64 a, F64 b) {
        U lo = bind(a.lo + b.lo);
        return {a.hi + b.hi + sel(lo < a.lo, k(1), k(0)), lo};
    }
    F64 sub64(F64 a, F64 b) { return {a.hi - b.hi - sel(a.lo < b.lo, k(1), k(0)), a.lo - b.lo}; }

    F64 shl64_const(F64 a, int n) {  // 1 <= n <= 31
        return {(a.hi << k(n)) | (a.lo >> k(32 - n)), a.lo << k(n)};
    }

    // a << n for n in [0, 63].
    F64 shl64(F64 a, U n) {
        n = bind(n);
        U s = bind(n & k(31));
        B big = n >= k(32);
        U carry = (a.lo >> k(1)) >> (k(31) - s);
        return sel(big, F64{a.lo << s, k(0)}, F64{(a.hi << s) | carry, a.lo << s});
    }

    // a >> n for n in [0, 63] (bits shifted out are dropped).
    F64 shr64(F64 a, U n) {
        n = bind(n);
        U s = bind(n & k(31));
        B big = n >= k(32);
        U carry = (a.hi << k(1)) << (k(31) - s);
        return sel(big, F64{k(0), a.hi >> s}, F64{a.hi >> s, (a.lo >> s) | carry});
    }

    // a >> n for any n (unsigned), OR-ing every shifted-out bit into bit 0.
    F64 shr64_jam(F64 a, U n) {
        a = bind(a);
        n = bind(n);
        U s = bind(n & k(31));
        U low_mask = (k(1) << s) - k(1);
        B small = n < k(32);
        B big = n >= k(32) && n < k(64);
        F64 shifted = shr64(a, sel(n < k(64), n, k(0)));
        B lost = (small && (a.lo & low_mask) != k(0)) ||
               (big && (a.lo != k(0) || (a.hi & low_mask) != k(0))) ||
               (!small && !big && !is_zero64(a));
        F64 kept = sel(small || big, shifted, F64{k(0), k(0)});
        return {kept.hi, kept.lo | sel(lost, k(1), k(0))};
    }

    // Leading zero count of a uint32 (32 for zero), by halving; avoids
    // relying on a backend intrinsic.
    U clz32(U x) {
        x = bind(x);
        U n = k(0);
        const int steps[5] = {16, 8, 4, 2, 1};
        for (int s : steps) {
            B empty = ops.bind_bool((x >> k(32 - s)) == k(0));
            n = bind(sel(empty, n + k(s), n));
            x = bind(sel(empty, x << k(s), x));
        }
        return sel(x == k(0), n + k(1), n);
    }
    U clz64(F64 a) { return sel(a.hi == k(0), k(32) + clz32(a.lo), clz32(a.hi)); }

    // Full 32 x 32 -> 64-bit product from 16-bit halves.
    F64 mul32(U a, U b) {
        U a1 = a >> k(16), a0 = a & k(0xFFFF), b1 = b >> k(16), b0 = b & k(0xFFFF);
        U p00 = bind(a0 * b0), p01 = bind(a0 * b1), p10 = bind(a1 * b0);
        U mid = bind(p01 + p10);
        U mid_carry = sel(mid < p01, k(0x10000), k(0));
        U lo = bind(p00 + (mid << k(16)));
        U hi = a1 * b1 + (mid >> k(16)) + mid_carry + sel(lo < p00, k(1), k(0));
        return {bind(hi), lo};
    }

    // High 64 bits of a 64 x 64 product, with bit 0 OR-ed with "low 64 bits non-zero".
    F64 mul64_high_jam(F64 a, F64 b) {
        a = bind(a);
        b = bind(b);
        F64 ll = mul32(a.lo, b.lo), lh = mul32(a.lo, b.hi), hl = mul32(a.hi, b.lo), hh = mul32(a.hi, b.hi);
        // Column 1 (bits 32..63): ll.hi + lh.lo + hl.lo, carries into column 2.
        F64 c1 = add64(add64(F64{k(0), ll.hi}, F64{k(0), lh.lo}), F64{k(0), hl.lo});
        c1 = bind(c1);
        F64 high = add64(add64(hh, F64{k(0), lh.hi}), add64(F64{k(0), hl.hi}, F64{k(0), c1.hi}));
        B low_nonzero = ll.lo != k(0) || c1.lo != k(0);
        return {high.hi, high.lo | sel(low_nonzero, k(1), k(0))};
    }

    U exponent_field(F64 a) { return (a.hi >> k(20)) & k(0x7FF); }
    F64 significand(F64 a, U field) {
        return {sel(field == k(0), a.hi & k(kFractionHi), (a.hi & k(kFractionHi)) | k(kImplicitHi)), a.lo};
    }

    Normalized normalize(F64 a) {
        U field = bind(exponent_field(a));
        F64 m = bind(significand(a, field));
        U lz = clz64(m);
        U shift = bind(sel(lz > k(11), lz - k(11), k(0)));
        return {bind(sel(field == k(0), k(1), field) - shift), bind(shl64(m, shift))};
    }

    B is_nan(F64 a) {
        U mag = a.hi & k(kMagnitudeHi);
        return mag > k(kInfinityHi) || (mag == k(kInfinityHi) && a.lo != k(0));
    }
    B is_inf(F64 a) { return (a.hi & k(kMagnitudeHi)) == k(kInfinityHi) && a.lo == k(0); }
    B is_zero(F64 a) { return ((a.hi & k(kMagnitudeHi)) | a.lo) == k(0); }
    F64 default_nan() { return {k(kDefaultNaNHi), k(0)}; }

    // Total-order key of a non-NaN pattern (both zeros handled by the caller).
    F64 order_key(F64 a) {
        B negative = (a.hi & k(kSignHi)) != k(0);
        return sel(negative, F64{~a.hi, ~a.lo}, F64{a.hi | k(kSignHi), a.lo});
    }

    // SoftFloat softfloat_roundPackToF64 (round to nearest even).
    F64 round_pack(U sign, U exp, F64 sig) {
        sig = bind(sig);
        exp = bind(exp);
        B neg = ops.bind_bool(slt(exp, k(0)));
        F64 sig1 = bind(sel(neg, shr64_jam(sig, k(0) - exp), sig));
        U exp1 = sel(neg, k(0), exp);
        F64 rounded = add64(sig1, F64{k(0), k(0x200)});
        B overflow = !neg && (slt(k(0x7FD), exp) || (exp == k(0x7FD) && rounded.hi >= k(0x80000000u)));
        U round_bits = sig1.lo & k(0x3FF);
        F64 sig2 = bind(shr64(rounded, k(10)));
        sig2.lo = bind(sel(round_bits == k(0x200), sig2.lo & ~k(1), sig2.lo));
        U exp2 = sel(is_zero64(sig2), k(0), exp1);
        // Addition (not OR): the implicit bit of sig2 carries into the exponent.
        F64 packed{sign + (exp2 << k(20)) + sig2.hi, sig2.lo};
        return sel(overflow, F64{sign | k(kInfinityHi), k(0)}, packed);
    }
};

// Halide back end: values are uint32 Exprs, repeated values become Lets.
struct HalideOps {
    using U = Halide::Expr;
    using B = Halide::Expr;
    std::vector<std::pair<std::string, Halide::Expr>> lets;

    U k(uint32_t v) { return Halide::Internal::make_const(Halide::UInt(32), v); }
    U sel(B c, U a, U b) { return Halide::select(c, a, b); }
    // A bound uint32 value is wrapped in a same-type Reinterpret: Halide's
    // bounds inference gives a Reinterpret the bounds of its type (unbounded
    // for 32 bits) without looking inside, so no symbolic bound expression
    // grows along the dependency chain. Without it, compile time grows
    // exponentially with chain length (measured: a 24-step division did not
    // finish in 20 s). The simplifier removes the no-op Reinterpret later.
    U bind(U v) {
        v = Halide::cast<uint32_t>(v);
        if (v.as<Halide::Internal::Variable>() || Halide::Internal::is_const(v)) return v;
        return bind_any(Halide::Internal::Reinterpret::make(Halide::UInt(32), v));
    }
    B bind_bool(B v) { return bind_any(v); }
    U bind_any(Halide::Expr v) {
        if (v.as<Halide::Internal::Variable>() || Halide::Internal::is_const(v)) return v;
        std::string name = Halide::Internal::unique_name('f');
        lets.emplace_back(name, v);
        return Halide::Internal::Variable::make(v.type(), name);
    }
};

// Generator-facing API: F64 = {hi, lo} uint32 Exprs. Call wrap() on every
// final Expr taken out of the builder (it adds the Lets it depends on).
class Builder : public SoftF64<HalideOps> {
public:
    using F64 = SoftF64<HalideOps>::F64;
    static F64 from_bits(Halide::Expr hi, Halide::Expr lo) {
        return {Halide::cast<uint32_t>(hi), Halide::cast<uint32_t>(lo)};
    }
    Halide::Expr wrap(Halide::Expr e) const {
        for (auto it = ops.lets.rbegin(); it != ops.lets.rend(); ++it) e = Halide::Internal::Let::make(it->first, it->second, e);
        return e;
    }
};

}  // namespace ceyx_f64

#endif  // CEYX_SDK_F64_EXACT_H
