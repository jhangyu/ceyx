# fdlibm atan (vendored)

- `s_atan.c`: verbatim copy of FreeBSD msun `lib/msun/src/s_atan.c` (Sun fdlibm, license header in the file),
  from https://github.com/freebsd/freebsd-src at commit 0dd5a5603e7a33d976f8e6015620bbc79839c609
  (2024-01-28, last change to this file), SHA-256 562febb0fe60383526f7fda1a668f1186b2dcd2e0773b738d57f2ed30bdb6ebb.
  The Android NDK's bionic libm (`libm.a`, NDK 27) ships the same algorithm.
- `math_private.h`: ceyx stand-in providing the three macros `s_atan.c` uses and renaming its `atan` to
  `ceyx_fdlibm_atan` (the system libm `atan` is not replaced).
- `ceyx_fdlibm.h`: declaration for C++ callers.

Why: the DNG SDK's WarpFisheye calls `atan` per pixel (`dng_lens_correction.cpp`). macOS libm and bionic libm
differ by 1 ulp on part of that domain, so the SDK reference uses this one function on every platform and the
GPU reproduces it bit for bit (user ruling, ceyx docs/logs/2026-10-25/USER_QUESTIONS.md question 18 b).
Compiled into `dng_sdk` with `-ffp-contract=off` (cmake/pipeline.cmake).
