/* The vendored fdlibm atan (s_atan.c, see README.md). One implementation on
 * every platform, so the DNG SDK reference and the GPU reproduction
 * (generators/sdk_f64_exact.h) use the same function bit for bit. */
#ifndef CEYX_FDLIBM_H
#define CEYX_FDLIBM_H

#ifdef __cplusplus
extern "C" {
#endif

double ceyx_fdlibm_atan(double x);

#ifdef __cplusplus
}
#endif

#endif
