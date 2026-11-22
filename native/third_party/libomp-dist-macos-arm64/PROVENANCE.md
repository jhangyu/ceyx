# LLVM OpenMP runtime (libomp) — macOS arm64 — provenance

Committed dist of the LLVM OpenMP runtime the macOS decoder links against and
ships beside itself (`lib/libomp.dylib`, install name `@rpath/libomp.dylib`).
User ruling 2026-11-22 (ruling 4a): built from LLVM source for the project
deployment target, replacing the Homebrew bottle copies. Consumed by
native/cmake/generic_raw.cmake (the only OpenMP source on macOS; no Homebrew search).

| Field | Value |
|---|---|
| Source | `llvm-project-23.1.6.src.tar.xz`, tag `llvmorg-23.1.6` (GitHub release 2026-11-17, latest stable) |
| Tarball sha256 | `d3b86ab29cfb4445a6652e5c2642ccc75e04e38084dde3701d323320f35a31da` |
| Recipe | `python3 native/scripts/build_deps.py build libomp-stack --platform macos --arch arm64 --dist native/third_party/libomp-dist-macos-arm64` (native/scripts/deps/libomp_dist.py, shared with Windows) |
| Mode | `runtimes/ -DLLVM_ENABLE_RUNTIMES=openmp` (standalone openmp/ build removed in LLVM 23) |
| Flags | `CMAKE_OSX_ARCHITECTURES=arm64 CMAKE_OSX_DEPLOYMENT_TARGET=11.0 CMAKE_INSTALL_NAME_DIR=@rpath CMAKE_BUILD_TYPE=Release` |
| `lib/libomp.dylib` sha256 | `aa508c53269eff07e302d77a07421885f6a0c3bb2cadfc314ff77e50092f8da5` |
| Asserted by the recipe | `lipo -archs` = arm64, `vtool` minos = 11.0, install name `@rpath/libomp.dylib`, only libSystem imported, `__kmpc_fork_call` / `__kmpc_for_static_init_4` / `omp_get_num_threads` exported |
| Licence | Apache-2.0 with LLVM Exceptions, `share/licenses/libomp/LICENSE.TXT` |

The `.pins` stamp records the tag, tarball digest, platform and minos; the
recipe skips the rebuild while it matches.
