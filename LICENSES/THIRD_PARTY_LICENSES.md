# Third-Party Licenses

Components whose code is compiled or statically linked into the shipped binaries
(`libdng_decoder_native.dylib`, the Android `.so`, and any app bundle embedding them).
Redistributing those binaries carries the attribution obligations below.

Full license texts live with each component; this file is an index, not a substitute.

Completeness for LibRaw, RawSpeed, pugixml, zlib and libjpeg is confirmed by the
RAW acceptance review and is gated mechanically by `native/scripts/verify_raw_provenance.py`.

## Adobe DNG SDK

- Used for: DNG parsing, LJPEG tile decompression, OpcodeList2/3 (Stages 1–2).
- Linkage: compiled from source into the native library.
- License: Adobe DNG SDK License Agreement (royalty-free use, reproduction and
  distribution; see the agreement for the restrictions that apply).
- Text: `native/third_party/dng_sdk/LICENSE`.

## fdlibm atan (FreeBSD msun)

- Used for: the `atan` the DNG SDK's WarpFisheye opcode calls, one implementation
  on every platform (`native/third_party/fdlibm/README.md`).
- Source: `lib/msun/src/s_atan.c` from https://github.com/freebsd/freebsd-src at
  commit 0dd5a5603e7a33d976f8e6015620bbc79839c609, vendored verbatim as
  `native/third_party/fdlibm/s_atan.c`.
- Linkage: compiled from source into the native library (`dng_sdk`).
- License: Sun Microsystems fdlibm notice (use, copy, modify and distribute
  freely, provided the notice is preserved; no source-offer obligation).
- Text: header of `native/third_party/fdlibm/s_atan.c`.

## Halide

- Used for: AOT-compiled Stage 3/4 GPU kernels; the Halide runtime is linked into
  the native library.
- Linkage: statically linked runtime. The Halide binary distribution itself is not
  tracked in git — it is fetched by
  `python3 native/scripts/build_deps.py fetch halide` into
  `native/third_party/halide/`.
- License: MIT. Text ships inside the fetched distribution; upstream copy at
  <https://github.com/halide/Halide/blob/main/LICENSE.txt>.

## LibRaw

- Source: https://github.com/LibRaw/LibRaw.git
- Revision: `2ab632347ea003c96593eff2dc3105c91f5328e2`
- License: dual-licensed LGPL-2.1 / CDDL-1.0; this project elects **LGPL-2.1**.
- Linking: statically linked into `dng_decoder_native` (and the standalone
  `libraw_smoke` CPU-only diagnostic binary) on every platform. LGPL-2.1 static linking requires
  making relinkable object files, or the complete corresponding source,
  available to recipients of the built library. The full LibRaw source at
  the pinned revision is retained (untracked, fetched by
  `python3 native/scripts/build_deps.py fetch libraw`) and its provenance is
  recorded in `native/third_party/libraw/PROVENANCE.md`; the
  source offer is this repository plus that command.
- Full license text: `native/third_party/libraw/LICENSE.LGPL`
  (fetched into the vendored tree).

## RawSpeed (bundled RawSpeed3)

- Source: https://github.com/darktable-org/rawspeed.git
- Revision: `fbd0fe89c4fdc54debe32ff4f0894550a7968ae1` (see
  `native/third_party/libraw/PROVENANCE.md` for the pin
  substitution rationale vs. the originally planned revision)
- License: LGPL-2.1
- Linking: RawSpeed3 is compiled as a static library and linked only into
  the LibRaw target (`raw`), consumed via LibRaw's `open_file()`/`unpack()`;
  it is never exposed as a standalone target to `dng_decoder_native` or any
  Halide/AOT target (spec section 6.6). Same static-linking source-offer
  treatment as LibRaw above applies.

## pugixml

- Bundled by RawSpeed at the above revision; fetched at build configure
  time as a hash-pinned tarball (`pugixml-1.9.tar.gz`,
  SHA512-verified — see
  `native/third_party/libraw/RawSpeed3/rawspeed/cmake/Modules/Pugixml.cmake.in`).
- License: MIT.

## LibRaw-cmake

- Source: https://github.com/LibRaw/LibRaw-cmake.git
- Revision: `eb98e4325aef2ce85d2eb031c2ff18640ca616d3`
- License: MIT.
- Role: community-maintained CMake build overlay for LibRaw (LibRaw itself
  ships no CMakeLists.txt at the pinned revision, see
  `native/third_party/libraw/PROVENANCE.md`). Build-time only,
  contributes no source to the shipped library.

## libjpeg-turbo

- Used for: baseline/lossy JPEG decoding inside the Adobe DNG SDK (`qDNGUseLibJPEG=1`).
- Version: **3.2.1**, vendored source at `native/third_party/libjpeg-turbo/`
  (`native/cmake/third_party.cmake:111`).
- Linkage: **static** for the DNG SDK on every platform.
  - Android/Windows: built from the vendored source as a static library, no
    TurboJPEG API, no tools (NEON SIMD on arm64; x86 SIMD needs NASM, falls back
    to `WITH_SIMD=OFF` when absent). `native/cmake/third_party.cmake:83-111`.
  - macOS: links the static `libjpeg.a` from the Homebrew prefix when it holds
    every requested architecture; otherwise builds the vendored source (3.2.1,
    SIMD OFF) as a static library (`third_party.cmake:69,134,163-210`).
    Static, so no absolute `/opt/homebrew` load path enters the dylib.
- Shipped macOS dylib: RawSpeed3 links a separate **dynamic** `libjpeg.8.dylib`,
  built from the same 3.2.1 source at deployment target 11.0 and vendored per
  architecture in `native/third_party/jpegturbo-arm64/` and
  `native/third_party/jpegturbo-x86_64/` (`PROVENANCE.md` in each). Its install
  name is rewritten to `@rpath/libjpeg.8.dylib` (`native/cmake/generic_raw.cmake`
  shim) and it ships in the app's `Frameworks/`.
- License: IJG (Independent JPEG Group) License + Modified 3-clause BSD License;
  the SIMD sources and zlib are zlib-licensed; libspng (used only by the
  `cjpeg`/`djpeg` programs, not built or shipped here) is BSD-2-Clause and PNG
  Reference Library License v2. Permissive; no source-offer obligation.
- Text: `native/third_party/libjpeg-turbo/LICENSE.md` (the per-architecture
  dylib dirs carry a copy as `LICENSE.md`) and
  `native/third_party/libjpeg-turbo/README.ijg`.

## zlib

- macOS/Android: linked dynamically against the platform's `/usr/lib/libz.1.dylib`
  (macOS) or the NDK sysroot copy (Android) — not redistributed by this project.
  Probe at `native/CMakeLists.txt` `if(ANDROID)` zlib block.
- Windows: user-supplied `-DDNG_ZLIB_ROOT` prefix wins; otherwise fetched
  and statically built from source at configure time —
  `zlib-1.4.tar.gz` from https://github.com/madler/zlib, SHA256-pinned
  in `FetchContent_Declare(dng_zlib ...)` (no `zlib1.dll` runtime
  dependency, consistent with the static libjpeg-turbo policy).
- License: zlib License (permissive, no source-offer obligation).

## x3f-tools (Foveon X3F support, bundled by LibRaw)

- Source: Kalpanika x3f-tools, redistributed inside LibRaw at the pinned
  LibRaw revision as `native/third_party/libraw/src/x3f/`
  (`x3f_parse_process.cpp`, `x3f_utils_patched.cpp`) and
  `internal/x3f_tools.h`. No separate fetch: the code is part of the
  LibRaw source tree already vendored per the LibRaw entry above.
- License: BSD-3-Clause, as redistributed by LibRaw (see
  `native/third_party/libraw/LICENSE.LGPL` /
  `native/third_party/libraw/COPYRIGHT` for LibRaw's own
  bundling notice).
- Build policy: dead code before Foveon X3F support was enabled (compiled but entirely
  inside `#ifdef USE_X3FTOOLS`, never defined). `ENABLE_X3FTOOLS=ON` (set
  in `native/CMakeLists.txt`, see
  `native/third_party/libraw/PROVENANCE.md` "Foveon X3F
  support") makes the LibRaw-cmake overlay define
  `USE_X3FTOOLS`, so this code now ships live in `dng_decoder_native`.
  Permissive license; no source-offer obligation beyond what LibRaw's own
  entry already provides.

## LLVM OpenMP runtime (libomp)

- Source: LLVM OpenMP runtime https://openmp.llvm.org/, built from the
  `llvmorg-23.1.6` source tarball by `native/scripts/deps/libomp_dist.py`
  (`build_deps.py build libomp-stack`) for macOS (one dist per arch,
  `native/third_party/libomp-dist-macos-<arch>/`, about 1 MB each, committed
  directly) and Windows (`native/third_party/libomp-dist-windows*`). See each
  dist's `PROVENANCE.md` for the pin and digests.
- License: **Apache License v2.0 with LLVM Exceptions**, per the
  `share/licenses/libomp/LICENSE.TXT` in each dist.
- Redistribution obligations (Apache-2.0 §4): the licence text ships in-tree in
  each dist, and the binary is built from unmodified upstream source — no
  "Modifications" notice is required. The LLVM Exception removes the
  obligation to attribute in object-code form when the runtime is merely
  linked, but the licence file is retained regardless. No source-offer
  obligation (not a copyleft licence).
- Build policy: desktop only. `CEYX_ENABLE_DESKTOP_OPENMP`
  (`native/cmake/tests.cmake`) is ON for macOS/Linux/Windows and OFF for
  iOS/Android, so **libomp is not redistributed in mobile builds**; those use
  the `std::thread` pool from project patch 09 instead.
- **Shipping note:** `libdng_decoder_native.dylib` links
  `@rpath/libomp.dylib`, so a packaged macOS app must include `libomp.dylib`
  in its `Frameworks/` directory alongside `liblcms2`/`libjpeg`. The build
  stages this copy automatically for dev/test builds; app packaging is
  tracked separately.

## libheif

- Used for: HEIF/AVIF container parsing, primary-item selection, `irot`/`imir`
  transform handling, and YUV to RGBA colour conversion for `.heic`/`.heif`.
- Version: **1.23.7**
- Source: <https://github.com/strukturag/libheif/releases/download/v1.23.7/libheif-1.23.7.tar.gz>
- SHA-256: `f7483e818503ea6224c8863e4a56ac02c7089021a98472c811c12aa19faf2475`
- License: **LGPL-3.0-or-later** (`LICENSES/LGPL-3.0.txt`). The sample
  applications and the Go/C++ wrappers are MIT, and none of them are built or
  shipped.
- Linkage: **dynamic**. Built as a separate shared library `libheif.1.dylib`,
  vendored by `python3 native/scripts/build_deps.py --component heif-stack`
  (the former Unix HEIF shell script was deleted) into
  `native/third_party/heif-dist/` and staged next to
  `libdng_decoder_native.dylib`. `@rpath/libheif.1.dylib` install name.

## libde265

- Used for: HEVC (H.265) intra decoding of the coded image item behind libheif.
- Version: **1.1.3**
- Source: <https://github.com/strukturag/libde265/releases/download/v1.1.3/libde265-1.1.3.tar.gz>
- SHA-256: `554228bd17788c99a7e63b37ab5634722190e6e2bf60c1dcb01cef328e133905`
- License: **LGPL-3.0-or-later** (`LICENSES/LGPL-3.0.txt`).
- Linkage: **dynamic**. Built as `libde265.0.dylib`, `@rpath/libde265.0.dylib`
  install name, `ENABLE_ENCODER=OFF` (decode-only).

## kvazaar

- Used for: HEVC encoding, statically linked into the shipped `libheif` (not a
  separate library file) so `.heic` files can be produced, not just read.
- Version: **2.3.2**
- Source: <https://github.com/ultravideo/kvazaar/releases/download/v2.3.2/kvazaar-2.3.2.tar.gz>
- SHA-256: `b95d2e20f2b0d8d7ed320055740be2e7a730abe28b153b5a788cfca371cc38b2`
- License: **BSD-3-Clause**.
- Linkage: **static**, built as `libkvazaar.a` and linked into `libheif`
  (`ENABLE_PLUGIN_LOADING=OFF`, so every enabled codec compiles directly into
  `libheif` rather than being dlopen-ed from a plugin directory).

## aom (libaom)

- Used for: AV1 encode and decode, i.e. AVIF import and export. Statically
  linked into the shipped `libheif`.
- Version: **3.15.3**
- Source: <https://storage.googleapis.com/aom-releases/libaom-3.15.3.tar.gz>
- SHA-256: `12c01dc731ed7b5a999e28120b45bf58a002ba3435a4ba2cfbc1e084a27c9c04`
- License: **BSD-2-Clause AND Alliance-for-Open-Media-Patent-License-1.0**. The
  patent grant is a separate document layered on top of the BSD-2 copyright
  license, not a substitute for it — the vendored licence files include both
  `LICENSE*` (BSD-2) and `PATENTS*` (the AOM patent grant) for this reason.
- Linkage: **static**, built as `libaom.a` and linked into `libheif`.

## libwebp

- Used for: WebP still-image decode (`CeyxStillDecoderService`) and encode
  (`CeyxEncodeService`, gated by `CEYX_ENABLE_WEBP`).
- Version: **1.6.0**
- License: **BSD-3-Clause**.
- Linkage: **static**, on every desktop platform (`native/cmake/encode.cmake`,
  `find_package(WebP CONFIG)`).

## libjxl

- Used for: JPEG XL still-image decode (`CeyxStillDecoderService`) and encode
  (`CeyxEncodeService`, gated by `CEYX_ENABLE_JXL`).
- Version: **0.13.0**
- Source: <https://github.com/libjxl/libjxl.git> (tag `v0.13.0`, built from
  source with its `third_party/brotli`, `third_party/highway` and
  `third_party/skcms` submodules; no upstream release tarball packages those
  submodules, so the pin is the tag/commit rather than a tarball SHA-256).
- License: **BSD-3-Clause**.
- Linkage: **static** (`native/cmake/jxl.cmake`).

### Why dynamic linking (libheif/libde265) and static linking (kvazaar/aom/libwebp/libjxl)

libheif and libde265 are LGPL-3.0-or-later. Shipping them as separate,
replaceable `.dylib` files satisfies LGPL-3 section 4(d)(1) directly: a user
can replace `libheif.1.dylib` / `libde265.0.dylib` in
`<App>.app/Contents/Frameworks/` with their own build. Static linking of
libheif/libde265 into `dng_decoder_native` is deliberately NOT done, because
it would trigger section 4(d)(0)'s duty to ship relinkable object files with
every release.

kvazaar and aom are the encoders that make the shipped `libheif` build
encode-capable (`WITH_KVAZAAR=ON`, `WITH_AOM_ENCODER=ON`); both are
permissively licensed, so linking them statically into `libheif` creates no
source-availability obligation beyond the existing LGPL-3 one for
libheif/libde265 itself. `WITH_X265=OFF` stays off — x265 is GPL-2.0, and
letting it in would contaminate the whole binary; `aom_codec_av1_cx`/
`aom_codec_av1_dx` and `kvz_api_get` are asserted present, and `x265_encoder`
is asserted absent, by the build's own symbol checks (`native/scripts/deps/
heif.py`). libwebp and libjxl are independent static dependencies (not part
of the HEIF stack) linked in for their own encode/decode paths; both are
permissively licensed and carry no linkage restrictions either way.

Complete corresponding source for the HEIF-stack components is the tarballs
at the URLs and hashes above, built with the flags recorded in
`native/scripts/deps/heif.py` (Python carrier; the legacy
the former Unix HEIF shell script was deleted) and
`native/third_party/heif-dist/PROVENANCE.md`.
