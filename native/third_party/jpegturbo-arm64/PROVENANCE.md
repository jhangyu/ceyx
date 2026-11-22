# Vendored libjpeg-turbo (libjpeg.8.dylib) — arm64 macOS

Built from the upstream libjpeg-turbo source at the project macOS deployment
target, so the shipped macOS floor is not raised by this binary.

| | |
|---|---|
| Version | **3.2.1** (same as `jpegturbo-x86_64/`) |
| Source | `libjpeg-turbo-3.2.1.tar.gz`, GitHub release 3.2.1 (2026-10-27) |
| Source sha256 | `c27ad72a68da151177929aa969ae773a2da5ac2af9ce946079314fdac8cece7f` (equals the GitHub release asset digest) |
| Same source as | `native/third_party/libjpeg-turbo/` (vendored source tree) |
| Build | `cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 -DCMAKE_OSX_ARCHITECTURES=arm64 -DENABLE_SHARED=ON -DENABLE_STATIC=OFF -DWITH_JPEG8=1 -DWITH_TURBOJPEG=OFF -DWITH_TOOLS=OFF -DWITH_TESTS=OFF -DCMAKE_INSTALL_NAME_DIR=@@HOMEBREW_PREFIX@@/opt/jpeg-turbo/lib` |
| Files | `lib/libjpeg.8.dylib` (the real file `libjpeg.8.3.2.dylib`, symlink dereferenced), `include/*.h`, `LICENSE.md` |
| `lib/libjpeg.8.dylib` sha256 | `29ad00f257cea8bd5c3bc1374dbc284a279157753fb458062a0edbc49cbed7b0` |

## Measured

| Check | Command | Result |
|---|---|---|
| Architecture | `lipo -info lib/libjpeg.8.dylib` | arm64, single arch |
| Floor | `otool -l lib/libjpeg.8.dylib` / `read_min_runtime.py` | `LC_BUILD_VERSION minos 11.0` |
| Dependencies | `otool -L lib/libjpeg.8.dylib` | self + `/usr/lib/libSystem.B.dylib` only |
| Headers | diff against previous 3.2.0 headers | only `LIBJPEG_TURBO_VERSION` and `_NUMBER` differ (JPEG8 API, `JPEG_LIB_VERSION 80`) |

## Install name

`LC_ID_DYLIB` is `@@HOMEBREW_PREFIX@@/opt/jpeg-turbo/lib/libjpeg.8.dylib`, the
same placeholder the earlier Homebrew-bottle copy carried. The build system
rewrites install names for this class of vendored dylib at link time, so the
consumers (`native/cmake/generic_raw.cmake` shim, `bundle_macos_dylib_deps.py`)
are unchanged.

## License
IJG AND Zlib AND BSD-3-Clause (`LICENSE.md`, byte-identical to the source tree's).
