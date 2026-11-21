# libjxl distribution — provenance

Built by `native/scripts/build_deps.py fetch libjxl`. Nothing under this directory
is tracked except this file.

## Pin mechanism (commit-SHA based, not a tarball SHA-256)

Upstream libjxl has never published a release asset that is a source tarball
including the `third_party/highway` and `third_party/brotli` git
submodules the static build requires (checked via the GitHub Releases API
across every tag from v0.6 through v0.12.0, 2026-08-30; still true for v0.13.0, 2026-11-22). Only prebuilt binary
archives and a submodule-free `archive/refs/tags` snapshot exist. So the pin
here is `git clone` at a tagged commit plus selective `git submodule
update --init` for only the submodules the static core library links
(brotli, highway, skcms), with the full submodule SHA set recorded below —
equivalent verifiability to a tarball hash, and the only mechanism that
preserves "bundled submodules, not system copies" for highway and brotli.

- Tag: `v0.13.0` (latest stable per the GitHub Releases API as of
  2026-11-22).
- Commit: `5a7da83447212fe4900fc29ce97430b881caa67e`
- Arch: `arm64`

### Submodule pins (`git submodule status` for the submodules linked into
the static core library: brotli, highway, skcms)

```
 db24a98aed38a16de78cc05ca15cdd8dc2a0d92d third_party/brotli (db24a98)
 457c891775a7397bdb0376bb1031e6e027af1c48 third_party/highway (457c891)
 96d9171c94b937a1b5f0293de7309ac16311b722 third_party/skcms (96d9171)
```

## Licence and linkage

libjxl, brotli and skcms are BSD-3-Clause; highway (Google) is Apache-2.0. All
four are linked **statically** into `libdng_decoder_native` — BSD-3/Apache-2.0
carry no relink duty, unlike the LGPL-3 heif-dist, which is why this dist is
static where heif-dist is dynamic (see cmake/jxl.cmake). skcms is pulled in
because this dist builds with `-DJPEGXL_ENABLE_SKCMS=ON`; its object code
ships inside `libjxl_cms.a`, which libjxl.a's `JxlGetDefaultCms` requires at
link time (confirmed via `nm`: undefined `U _JxlGetDefaultCms` in libjxl.a,
defined `T _JxlGetDefaultCms` only in libjxl_cms.a — an encode/decode consumer
linking libjxl.a without libjxl_cms.a fails at link time). Licence files for
all four are vendored under `share/licenses/{libjxl,highway,brotli,skcms}/`
and must ship alongside any distributed build that includes JXL support.

## Static libraries

`libjxl.a`, `libjxl_cms.a`, `libjxl_threads.a`, `libhwy.a`,
`libbrotlicommon.a`, `libbrotlidec.a`, `libbrotlienc.a` — all release-built
with `CMAKE_BUILD_TYPE=Release` and stripped of debug symbols (ruling Q5)
before being written here.
