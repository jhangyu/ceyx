# pipeline.cmake - dng_sdk and the dng_decoder_native source set
#
# Extracted verbatim from native/CMakeLists.txt. Included via
# include() (not add_subdirectory()) so variable scope and target resolution
# stay identical to the monolith.
# =============================================================================
# dng_sdk, dng_decoder_native, and test targets are skipped when
# building only host-side generators (Stage 1 of cross-compile).
# =============================================================================
if(NOT DNG_HOST_GENERATORS_ONLY)

# Adobe DNG SDK
set(DNG_SDK_DIR ${THIRD_PARTY_DIR}/dng_sdk/source)
file(GLOB_RECURSE DNG_SOURCES "${DNG_SDK_DIR}/*.cpp")
list(REMOVE_ITEM DNG_SOURCES "${DNG_SDK_DIR}/dng_xmp_sdk.cpp" "${DNG_SDK_DIR}/dng_xmp.cpp")

# Halide-accelerated bridge implementations (Stage3 demosaic, warp, Stage4 render).
    # Bridge .cpp live in src/ (auto-discovered by glob for dng_decoder_native;
    # explicitly listed for standalone test targets).
    # Production/test_decode call the AOT entry directly and fail fast if GPU is unsupported.

# Inject our XMP stubs into the base DNG SDK library so its internal references resolve
list(APPEND DNG_SOURCES "${SRC_DIR}/pipeline/dng_xmp_stub.cpp")
# Vendored fdlibm atan: the SDK's WarpFisheye calls it instead of the platform
# libm atan, one function on every platform (third_party/fdlibm/README.md).
list(APPEND DNG_SOURCES "${THIRD_PARTY_DIR}/fdlibm/s_atan.c")

add_library(dng_sdk STATIC ${DNG_SOURCES})
# Route A adoption (P16, 2026-06-12): pin the SDK render reference to IEEE stepwise.
# The Stage4 99.62 dB ±1 LSB residual is solely the default clang -ffp-contract=on
# FMA grouping in the SDK render math (P2-1 forensics). The render bottlenecks
# (RefBaseline* in dng_reference.cpp + the inline dng_1d_table::Interpolate lerp +
# matrix/spline/huesat helpers) are *inline-shared across many TUs*; per-source
# COMPILE_OPTIONS leaves a residual 98 px ±1 LSB because COMDAT folding can still
# bind a call to a contract=on copy emitted by an un-pinned TU. The robust fix that
# reproduces the P2-1 private-build (-ffp-contract=off whole libdng_sdk → byte-exact
# vs Halide strict, 0 diff) is a library-wide option. Stage1/2/3 outputs quantize to
# uint16 and are empirically unaffected (PSNR 999 + Stage3 SHA unchanged — see
# Task_P16_routeA_adoption.md). The Halide Metal strict_float Stage4 kernel is the
# matching GPU side; together Stage4-isolated is byte-exact.
# W3 (2026-08-21, Windows port, risk R3): the flag above is load-bearing, not a
# style choice, so the Windows toolchain is *chosen* by it rather than the other
# way round. clang-cl accepts the clang driver spelling when it is routed
# through /clang:; MSVC's cl.exe has no equivalent (/fp:strict is a different,
# stronger-but-not-identical guarantee and has never been validated against the
# byte-exact Stage4 reference), so cl.exe is rejected at configure time instead
# of silently producing a different colour pipeline. Override deliberately with
# -DDNG_ALLOW_MSVC_FP_CONTRACT=ON if you are re-baselining the colour gate.
option(DNG_ALLOW_MSVC_FP_CONTRACT
       "Allow building with MSVC cl.exe despite the missing -ffp-contract=off equivalent (colour byte-exactness is then UNVERIFIED)"
       OFF)
if(MSVC AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(dng_sdk PRIVATE /clang:-ffp-contract=off)
    elseif(DNG_ALLOW_MSVC_FP_CONTRACT)
        message(WARNING "Building dng_sdk with cl.exe: -ffp-contract=off has no "
                        "equivalent, Stage4 colour byte-exactness is UNVERIFIED.")
        target_compile_options(dng_sdk PRIVATE /fp:strict)
    else()
        message(FATAL_ERROR
            "dng_sdk requires -ffp-contract=off (see the Route A note above); "
            "cl.exe does not support it. Configure with clang-cl, e.g. the "
            "'windows-vulkan' preset (-DCMAKE_CXX_COMPILER=clang-cl), or set "
            "-DDNG_ALLOW_MSVC_FP_CONTRACT=ON to accept an unverified colour path.")
    endif()
else()
    target_compile_options(dng_sdk PRIVATE -ffp-contract=off)
endif()
# The GPU opcode module's host side repeats SDK float arithmetic (parameter
# tables, warp source rects) and must round like the SDK: same flag, same
# reason as above (OL3_GPU_DESIGN.md 1.4). Source property, so every target
# that compiles these files (library and static test images) gets it.
if(MSVC AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(DNG_SDK_FP_CONTRACT_OFF "/clang:-ffp-contract=off")
else()
    set(DNG_SDK_FP_CONTRACT_OFF "-ffp-contract=off")
endif()
file(GLOB DNG_OPCODE_GPU_HOST_SOURCES CONFIGURE_DEPENDS
    "${SRC_DIR}/pipeline/dng_opcode_gpu*.cpp")
set_source_files_properties(${DNG_OPCODE_GPU_HOST_SOURCES}
    "${SRC_DIR}/pipeline/dng_cfa_interpolation_table.cpp"
    "${SRC_DIR}/pipeline/dng_warp_halide.cpp"
    "${SRC_DIR}/pipeline/dng_warp_position_bound.cpp"
    "${SRC_DIR}/pipeline/dng_warp_sdk_geometry.cpp"
    PROPERTIES COMPILE_OPTIONS "${DNG_SDK_FP_CONTRACT_OFF}")
target_include_directories(dng_sdk PUBLIC ${DNG_SDK_DIR} ${INC_DIR})
target_include_directories(dng_sdk PRIVATE ${THIRD_PARTY_DIR}/fdlibm)
if(DNG_USE_LIBJPEG)
    target_compile_definitions(dng_sdk PUBLIC qDNGThreadSafe=1 qDNGXMPDocOps=0 qDNGXMPFiles=0 qDNGUseLibJPEG=1)
else()
    target_compile_definitions(dng_sdk PUBLIC qDNGThreadSafe=1 qDNGXMPDocOps=0 qDNGXMPFiles=0 qDNGUseLibJPEG=0)
endif()
if(ANDROID)
    target_compile_definitions(dng_sdk PUBLIC qDNG64Bit=1)
endif()
if(DNG_USE_LIBJPEG)
    target_include_directories(dng_sdk PUBLIC ${JPEG_INCLUDE_DIRS})
    target_link_libraries(dng_sdk ZLIB::ZLIB ${JPEG_LIBRARIES})
else()
    target_link_libraries(dng_sdk ZLIB::ZLIB)
endif()

# Native library
# Pipeline sources live under src/pipeline/,
# FFI sources under src/ffi/, generator sources moved entirely out of SRC_DIR to
# native/generators/. GLOB_RECURSE already recurses into subdirectories, and every
# EXCLUDE REGEX below is anchored with a ".*/" prefix (path-independent basename
# match), so the resulting NATIVE_SOURCES set is unchanged by the move — verified
# by target-dump diff in the acceptance step, not just by inspection.
# CONFIGURE_DEPENDS (R2, GPU-copy-elimination campaign): without it a NEW .cpp
# added under src/ is invisible to every --skip-configure build until someone
# happens to reconfigure — the arena TU was silently absent from a full build.
file(GLOB_RECURSE NATIVE_SOURCES CONFIGURE_DEPENDS "${SRC_DIR}/*.cpp")
# The CPU demosaic oracle is test-only. The kernel tests compile
# it themselves; keeping it in the dylib exported the reference symbols from
# the production ABI.
list(FILTER NATIVE_SOURCES EXCLUDE REGEX ".*/raw_demosaic_reference\\.cpp$")
# The precompiled Metal kernel loader and the Metal pipeline archive reach
# every image through the `halide_runtime` target on the Metal backend only
# (cmake/halide_aot.cmake).
list(FILTER NATIVE_SOURCES EXCLUDE REGEX ".*/metal_kernel_library_loader\\.cpp$")
list(FILTER NATIVE_SOURCES EXCLUDE REGEX ".*/metal_pipeline_archive\\.cpp$")
# The background pipeline compile scheduler reaches every image through the
# `halide_runtime` target on every backend (cmake/halide_aot.cmake).
list(FILTER NATIVE_SOURCES EXCLUDE REGEX ".*/gpu_pipeline_precompile\\.cpp$")
# src/pipeline/heif_decode.cpp includes libheif/heif.h, which is
# only on an include path when DNG_ENABLE_HEIF is ON (cmake/heif.cmake). The
# GLOB_RECURSE above would otherwise sweep it into
# dng_decoder_native in OFF builds too and break them.
if(NOT DNG_ENABLE_HEIF)
    list(FILTER NATIVE_SOURCES EXCLUDE REGEX ".*/heif_decode\\.cpp$")
endif()
# Bridge .cpp moved from dng_sdk_custom/source/ into src/;
# now auto-discovered by file(GLOB_RECURSE) above.

add_library(dng_decoder_native SHARED ${NATIVE_SOURCES})
target_include_directories(dng_decoder_native PUBLIC
    ${INC_DIR}
    ${SRC_DIR}/pipeline
    ${DNG_SDK_DIR})
if(DNG_USE_LIBJPEG)
    target_link_libraries(dng_decoder_native dng_sdk ${JPEG_LIBRARIES})
else()
    target_link_libraries(dng_decoder_native dng_sdk)
endif()

if(APPLE)
    # This dylib ships inside distributed app bundles; find_package()-resolved
    # deps (libjpeg-turbo) point at absolute Homebrew paths that only exist on
    # this dev machine. Vendor them next to the built dylib and repoint load
    # commands at @rpath so the bundle is self-contained. (lcms2 no longer
    # appears here: ENABLE_LCMS is forced
    # OFF, so this dylib never links lcms2 on any platform.)
    add_custom_command(TARGET dng_decoder_native POST_BUILD
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/scripts/bundle_macos_dylib_deps.py
                $<TARGET_FILE:dng_decoder_native>
        COMMENT "Vendoring Homebrew deps into dng_decoder_native")

    # Standing guard (R4 #16): fail the build if Halide's JIT module hooks stop
    # being inert. dng_copy_lock.cpp:240-253 declares one deviation from upstream
    # -- UseModule is not replicated -- and that deviation is safe ONLY while
    # halide_use_jit_module / halide_release_jit_module are empty AOT stubs.
    # An earlier review proved they are; this
    # makes that a standing fact instead of a point-in-time one. The check runs a
    # positive control on EVERY invocation and exits non-zero -- never 0 -- if it
    # finds no subject, an absent symbol, or a control that did not fire.
    # Runs AFTER the vendoring step above so the image checked is the image that
    # ships, not an intermediate.
    add_custom_command(TARGET dng_decoder_native POST_BUILD
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_jit_inert.py
                $<TARGET_FILE:dng_decoder_native>
        COMMENT "Checking Halide JIT module hooks are still inert")
else()
    # Declared skip, not a silent one. The guard is Mach-O/otool-based, and the
    # deviation it protects lives in dng_copy_lock.cpp, which compiles only under
    # __APPLE__. On Linux/Windows/Android there is nothing
    # to guard, so the POST_BUILD step is never registered and CANNOT fail those
    # legs. Announced anyway: a check that is absent without saying so is
    # indistinguishable from a check that was never written.
    message(STATUS "JITGUARD: NOT APPLICABLE on this platform -- the guarded "
                   "deviation (dng_copy_lock.cpp) is Apple-only, so no JIT "
                   "inertness check is registered for this build.")
endif()

endif() # NOT DNG_HOST_GENERATORS_ONLY
