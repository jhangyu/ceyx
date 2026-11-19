#ifndef CEYX_DF32_FAST_POSITION_H
#define CEYX_DF32_FAST_POSITION_H

// Fast path of the exact warp's sample position (radial branch of DNG SDK
// dng_filter_warp::GetSrcPixelPosition): the same operation sequence in
// double-f32 (DW: hi + lo, two binary32 values), then the 1/32 subsample bin
// floor (32 * sPos) when it provably equals the SDK's real64 bin.
//
// Every operation is one IEEE binary32 round-to-nearest operation: no FMA, no
// reassociation (Halide strict_float; the Vulkan runtime fork decorates every
// float op NoContraction; Metal compiles with fastMath off). The error-free
// transforms below depend on that.
//   two_sum       TwoSum (Knuth), any operands
//   fast_two_sum  Fast2Sum (Dekker), |a| >= |b| or a == 0
//   two_prod      Dekker product with the Veltkamp split (C = 2^12 + 1)
//   add           AccurateDWPlusDW (Joldes, Muller, Popescu 2017, alg. 6)
//   mul           DWTimesDW1 (same paper, alg. 10 without FMA)
// The error bound B of the whole radial sequence is proved and computed on the
// host (native/src/pipeline/dng_warp_position_bound.h). bin() accepts a value
// only when [s - B, s + B] holds no multiple of 1/32; the host turns B into the
// thresholds `low` and `high` of the in-bin fraction (see bin()).
//
// The algorithm is written once over a float back end `Ops`: the Halide back
// end in dng_halide_utils.h and HostFloatOps below (for host-side checks; the
// host TU must be compiled with -ffp-contract=off).

#include <cmath>
#include <cstdint>
#include <cstring>

namespace ceyx_df32 {

template <class Ops>
class DoubleF32 {
public:
    using F = typename Ops::F;  // binary32 value
    using B = typename Ops::B;  // boolean
    using I = typename Ops::I;  // int32
    using U = typename Ops::U;  // uint32
    struct DW { F hi, lo; };

    Ops ops;

    DW add(DW x, DW y) {
        const DW s = two_sum(x.hi, y.hi);
        const DW t = two_sum(x.lo, y.lo);
        const F c = ops.add(s.lo, t.hi);
        const DW v = fast_two_sum(s.hi, c);
        const F w = ops.add(t.lo, v.lo);
        return fast_two_sum(v.hi, w);
    }

    DW mul(DW x, DW y) {
        const DW c = two_prod(x.hi, y.hi);
        const F tl = ops.mul(x.hi, y.lo);
        const F th = ops.mul(x.lo, y.hi);
        const F cl2 = ops.add(tl, th);
        const F cl3 = ops.add(c.lo, cl2);
        return fast_two_sum(c.hi, cl3);
    }

    // Min_real64 (x, 1.0) on the real value hi + lo.
    DW min_one(DW x) {
        const F one = ops.k(1.0f), zero = ops.k(0.0f);
        const B less = ops.lt(x.hi, one) || (ops.eq(x.hi, one) && ops.lt(x.lo, zero));
        return {ops.sel(less, x.hi, one), ops.sel(less, x.lo, zero)};
    }

    struct Bins { I h, v; };

    // The bins of both axes' radial sPos = center + diff * ratio, with
    // ratio = k0 + rr * (k1 + rr * (k2 + rr * k3)) and rr = Min (sqr_v + sqr_h, 1)
    // (SDK operation order), or -1 on both axes when the small-word guard
    // fails. Guard: a kernel-computed word w with 0 < |w| < 2^-100 may be a
    // binary32 subnormal (or have one in its error-free transform), which a
    // device may flush to zero, so the bound would not hold. Guarded: both
    // words of each computed operand of add(), the hi word of each computed
    // operand of mul() (m3, m2, m1, d_h, d_v both words; q2, q1, ratio hi);
    // rr is zero or >= 2^-46 (bound preconditions). The test is on the bits,
    // so it holds when the device flushes: (bits & 0x7fffffff) - 1 < key,
    // unsigned, folded by min.
    Bins radial_bins(DW sqr_v, DW sqr_h, const DW k[4], DW center_h, DW diff_h, DW center_v, DW diff_v,
                     I center_bin_h, I center_bin_v, F low, F high) {
        const DW rr = min_one(add(sqr_v, sqr_h));
        const DW m3 = mul(rr, k[3]);
        const DW q2 = add(k[2], m3);
        const DW m2 = mul(rr, q2);
        const DW q1 = add(k[1], m2);
        const DW m1 = mul(rr, q1);
        const DW ratio = add(k[0], m1);
        const DW d_h = mul(diff_h, ratio);
        const DW d_v = mul(diff_v, ratio);
        const F words[] = {m3.hi, m3.lo, q2.hi, m2.hi, m2.lo, q1.hi, m1.hi, m1.lo, ratio.hi,
                           d_h.hi, d_h.lo, d_v.hi, d_v.lo};
        U key = ops.small_word_key(words[0]);
        for (int i = 1; i < static_cast<int>(sizeof(words) / sizeof(words[0])); ++i) {
            key = ops.umin(key, ops.small_word_key(words[i]));
        }
        const B guard_failed = ops.ult(key, ops.ku(kSmallWordKey));
        const I bin_h = axis_bin(center_h, diff_h, d_h, center_bin_h, low, high);
        const I bin_v = axis_bin(center_v, diff_v, d_v, center_bin_v, low, high);
        return {ops.sel_i(guard_failed, ops.ki(-1), bin_h), ops.sel_i(guard_failed, ops.ki(-1), bin_v)};
    }

    // floor (32 * s_SDK) when provably known, else -1. t = 32 hi and
    // r = t - floor (t) are exact; frac = r + 32 lo is within 2^-23 of the real
    // u = 32 s - floor (t) (|frac| < 2). frac leaves [0, 1) whenever hi sits on
    // or next to a multiple of 1/32 (for |s| in [2^12, 2^13), 1 in 64 values of
    // hi is one), so it is reduced: g = floor (frac) (exact), part = frac - g
    // (within 2^-25), part within 2^-23 + 2^-25 < 2^-22 of u - g. The host sets
    // low >= 32 B + 2^-22 and high <= 1 - 32 B - 2^-22, so part in [low, high]
    // puts 32 s_SDK in the open bin (floor (t) + g, floor (t) + g + 1).
    // s.hi >= 0 and a bin >= 0 keep s_SDK > 0 (the bin is then the SDK's
    // (sInt << 5) | sFct); s.hi < 2^19 keeps f, g and f + g exact binary32
    // integers (below 2^24). NaN and infinity fail a comparison.
    I bin(DW s, F low, F high) {
        const F t = ops.mul(ops.k(32.0f), s.hi);
        const F f = ops.floor(t);
        const F frac = ops.add(ops.sub(t, f), ops.mul(ops.k(32.0f), s.lo));
        const F g = ops.floor(frac);
        const F part = ops.sub(frac, g);
        const F bin = ops.add(f, g);  // exact: integers below 2^24 (s.hi < 2^19)
        const B accept = ops.le(ops.k(0.0f), s.hi) && ops.lt(s.hi, ops.k(kMaxPosition)) &&
                         ops.le(low, part) && ops.le(part, high) && ops.le(ops.k(0.0f), bin);
        return ops.sel_i(accept, ops.to_i32(ops.sel(accept, bin, ops.k(0.0f))), ops.ki(-1));
    }

    // The bin of one axis' radial sPos = center + d, d = diff * ratio. diff = 0
    // gives the SDK's center + (+-0) = center exactly (ratio is finite), whose
    // bin the host passes as `center_bin` (-1 when not usable); everything
    // else goes through bin(). The bound's preconditions keep every |diff| at
    // 0 or >= 2^-46, so hi = 0 exactly when the real64 diff is 0.
    I axis_bin(DW center, DW diff, DW d, I center_bin, F low, F high) {
        const I general = bin(add(center, d), low, high);
        return ops.sel_i(ops.eq(diff.hi, ops.k(0.0f)), center_bin, general);
    }

    static constexpr float kMaxPosition = 524288.0f;  // 2^19
    // (bits (2^-100) = 0x0D800000) - 1: a word fails when
    // (bits & 0x7fffffff) - 1 < this, i.e. 0 < |w| < 2^-100.
    static constexpr uint32_t kSmallWordKey = 0x0D7FFFFFu;

private:
    static constexpr float kVeltkampSplit = 4097.0f;  // 2^12 + 1 for 24-bit significands

    DW two_sum(F a, F b) {
        const F s = ops.add(a, b);
        const F a1 = ops.sub(s, b);
        const F b1 = ops.sub(s, a1);
        return {s, ops.add(ops.sub(a, a1), ops.sub(b, b1))};
    }
    DW fast_two_sum(F a, F b) {
        const F s = ops.add(a, b);
        return {s, ops.sub(b, ops.sub(s, a))};
    }
    DW split(F a) {
        const F c = ops.mul(ops.k(kVeltkampSplit), a);
        const F high = ops.sub(c, ops.sub(c, a));
        return {high, ops.sub(a, high)};
    }
    DW two_prod(F a, F b) {
        const F p = ops.mul(a, b);
        const DW as = split(a), bs = split(b);
        const F e = ops.add(ops.add(ops.add(ops.sub(ops.mul(as.hi, bs.hi), p), ops.mul(as.hi, bs.lo)),
                                    ops.mul(as.lo, bs.hi)),
                            ops.mul(as.lo, bs.lo));
        return {p, e};
    }
};

// Host back end. Each operation is its own statement-level call, so no
// expression contracts even under -ffp-contract=on; build with
// -ffp-contract=off anyway.
struct HostFloatOps {
    using F = float;
    using B = bool;
    using I = int32_t;
    using U = uint32_t;
    static F k(float v) { return v; }
    static I ki(int32_t v) { return v; }
    static U ku(uint32_t v) { return v; }
    static U small_word_key(F w) {
        uint32_t bits;
        std::memcpy(&bits, &w, sizeof(bits));
        return (bits & 0x7fffffffu) - 1u;
    }
    static U umin(U a, U b) { return a < b ? a : b; }
    static B ult(U a, U b) { return a < b; }
    static F add(F a, F b) { return a + b; }
    static F sub(F a, F b) { return a - b; }
    static F mul(F a, F b) { return a * b; }
    static F floor(F a) { return std::floor(a); }
    static B lt(F a, F b) { return a < b; }
    static B le(F a, F b) { return a <= b; }
    static B eq(F a, F b) { return a == b; }
    static F sel(B c, F a, F b) { return c ? a : b; }
    static I sel_i(B c, I a, I b) { return c ? a : b; }
    static I to_i32(F a) { return static_cast<I>(a); }
};

}  // namespace ceyx_df32

#endif  // CEYX_DF32_FAST_POSITION_H
