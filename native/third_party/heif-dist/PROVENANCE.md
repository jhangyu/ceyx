# HEIF distribution — provenance

Built by `native/scripts/fetch_heif_deps.sh` (deleted, D9; superseded by
`native/scripts/build_deps.py build heif-stack`, the Python carrier proven
equivalent by the D6 gate). Nothing under this directory is tracked except
this file.

| Component | Version | Source | SHA-256 |
|---|---|---|---|
| libheif | 1.23.7 | https://github.com/strukturag/libheif/releases/download/v1.23.7/libheif-1.23.7.tar.gz | `f7483e818503ea6224c8863e4a56ac02c7089021a98472c811c12aa19faf2475` |
| libde265 | 1.1.3 | https://github.com/strukturag/libde265/releases/download/v1.1.3/libde265-1.1.3.tar.gz (built by the vcpkg overlay port `native/vcpkg/ports/libde265`, copied out of the vcpkg prefix) | `554228bd17788c99a7e63b37ab5634722190e6e2bf60c1dcb01cef328e133905` |
| kvazaar | 2.3.2 | https://github.com/ultravideo/kvazaar/releases/download/v2.3.2/kvazaar-2.3.2.tar.gz | `b95d2e20f2b0d8d7ed320055740be2e7a730abe28b153b5a788cfca371cc38b2` |
| libaom  | 3.15.3 | vcpkg registry port `aom` (override 3.15.3, baseline `b94b6bdc326c0faea9070b4862e0e0d4e4ac5396`; source https://aomedia.googlesource.com/aom tag v3.15.3), static archive copied out of the vcpkg prefix | pinned by the vcpkg port's SHA-512 |

Versions verified on 2026-11-22 against the GitHub releases API
(libheif, libde265, kvazaar) and the vcpkg registry at the pinned baseline
(aom). Each was the latest stable release on that date.

## Licence and linkage

libheif and libde265 are **LGPL-3.0-or-later**. They are built as **separate
shared libraries** and loaded dynamically, which satisfies LGPL-3 section
4(d)(1) outright: a user can replace `libheif.1.dylib` / `libde265.0.dylib`
(`libheif.so.1` / `libde265.so.0` on Linux) inside
`<App>.app/Contents/Frameworks/` (or the equivalent Linux install location).
Static linking of libheif/libde265 into `libdng_decoder_native` is
deliberately NOT done, because it would trigger the 4(d)(0) duty to ship
relinkable object files with every release.

kvazaar (BSD-3-Clause) and libaom (BSD-2-Clause **plus the separate Alliance
for Open Media Patent License 1.0**) are built as STATIC archives and linked
INTO libheif, because ENABLE_PLUGIN_LOADING=OFF. Neither is copyleft, so this
creates no source-availability obligation beyond the existing LGPL-3 one for
libheif and libde265. Licence and patent files are vendored under
`share/licenses/{libheif,libde265,kvazaar,aom}/`. x265 stays OFF: it is
GPL-2.0.

The corresponding source for any shipped binary is the tarball at the URL and
hash above, plus the exact configure flags recorded in the fetch script.

## Encode-enabled build

`WITH_LIBDE265=ON` (HEVC decode), `WITH_KVAZAAR=ON` (HEVC encode),
`WITH_AOM_DECODER=ON` and `WITH_AOM_ENCODER=ON` (AV1 decode + encode, i.e.
AVIF import and export) are all on. `WITH_X265=OFF` (x265 is GPL-2.0),
`WITH_DAV1D=OFF` and `WITH_RAV1E=OFF` (ruling D2) stay off, along with every
other libheif codec plugin. Plugin loading is off, so every enabled codec is
compiled into `libheif` rather than dlopen-ed from a plugin directory that
would not survive app-bundle packaging.

The fetch script asserts all of the following mechanically after the build:
`heif_decode_image` and `heif_context_get_encoder_for_format` are exported, a
`libde265` dependency is present (a libheif built without a working HEVC
decoder installs perfectly happily and then decodes nothing), `kvz_api_get`
is present (HEVC encoder actually compiled in), `aom_codec_av1_cx` AND
`aom_codec_av1_dx` are both present (AV1 encode and decode are independent
flags and one can silently be off while the other is on), and no
`x265_encoder` symbol exists anywhere in the output.

## Linux support (ruling Q3)

The script runs on `ubuntu-latest` as well as macOS. Platform differences
(`shasum` vs `sha256sum`, `otool -L` vs `ldd`, `nm -gU` vs `nm -D`, the
`.dylib` vs `.so.N` suffix, the `lipo -archs` universal-binary arch proof vs a
`file`-based 64-bit-ELF proof, and the macOS-only `CMAKE_OSX_*` args) are
gated behind a single `HOST_OS="$(uname -s)"` check near the top of the
script. No committed Linux dist exists; Linux always builds from source at
CI/build time.
