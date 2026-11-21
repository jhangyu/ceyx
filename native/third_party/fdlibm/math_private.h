/* Minimal stand-in for FreeBSD msun's math_private.h: only what the vendored
 * s_atan.c uses. The macro renames its atan() to ceyx_fdlibm_atan(), so the
 * system libm atan is never replaced and the DNG SDK calls this one
 * explicitly on every platform (see README.md). */
#ifndef CEYX_FDLIBM_MATH_PRIVATE_H
#define CEYX_FDLIBM_MATH_PRIVATE_H

#include <stdint.h>
#include <string.h>

typedef uint32_t u_int32_t;

#define GET_HIGH_WORD(i, d)                 \
    do {                                    \
        uint64_t ceyx_bits_;                \
        double ceyx_d_ = (d);               \
        memcpy(&ceyx_bits_, &ceyx_d_, 8);   \
        (i) = (int32_t)(ceyx_bits_ >> 32);  \
    } while (0)

#define GET_LOW_WORD(i, d)                  \
    do {                                    \
        uint64_t ceyx_bits_;                \
        double ceyx_d_ = (d);               \
        memcpy(&ceyx_bits_, &ceyx_d_, 8);   \
        (i) = (u_int32_t)ceyx_bits_;        \
    } while (0)

/* No atanl alias: only the double function is exported. */
#define __weak_reference(sym, alias) typedef int ceyx_fdlibm_no_weak_reference_

#define atan ceyx_fdlibm_atan

#endif
