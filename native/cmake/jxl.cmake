# jxl.cmake - JPEG XL encode + decode route (2026-08-30 codec expansion).
#
# STATIC, unlike the heif dist. Three reasons, in order of weight:
#   1. libjxl is BSD-3-Clause: there is no LGPL relink duty pushing us toward a
#      separate shared library, which is the ONLY reason the heif dist is
#      dynamic (heif-dist/PROVENANCE.md:17-23).
#   2. third_party.cmake's 2026-08-17 App-Sandbox rule: every extra dylib is
#      another @rpath entry to stage, codesign and bundle on macOS, and another
#      DLL that must sit beside the decoder on Windows.
#   3. libjxl drags in highway AND brotli, so a dynamic choice would mean three
#      new shipped binaries per platform instead of zero.
#
# Absent dist is a SOFT degradation (message(WARNING), not FATAL_ERROR),
# matching CEYX_ENABLE_WEBP (cmake/encode.cmake:16-18) and deliberately unlike
# DNG_ENABLE_HEIF's hard gate (cmake/heif.cmake:62-82): src/jxl_codec.cpp
# compiles with CEYX_ENABLE_JXL=0 into entries that return the "unsupported"
# code, and the symbols stay exported so a Dart lookup still succeeds and the
# caller gets a defined error instead of a crash.
#
# Included (not add_subdirectory'd) from native/CMakeLists.txt after
# cmake/encode.cmake, so dng_decoder_native already exists as a target.
if(NOT DNG_HOST_GENERATORS_ONLY)

option(CEYX_ENABLE_JXL
       "Build the JPEG XL encode/decode route (vendored static libjxl dist)" ON)

set(CEYX_JXL_ENABLED 0)
if(CEYX_ENABLE_JXL)
    # Arch-suffixed dists first, then the historical unsuffixed path -- the
    # macOS CI builds arm64 natively and cross-compiles x86_64 on the SAME
    # runner (macos_build.yml:83-101), and a shared tree must not have one arch
    # clobber the other.
    set(JXL_DIST_HINTS "${THIRD_PARTY_DIR}/libjxl-dist")
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
        set(JXL_DIST_HINTS "")
        foreach(_jxl_arch IN LISTS CMAKE_OSX_ARCHITECTURES)
            list(APPEND JXL_DIST_HINTS "${THIRD_PARTY_DIR}/libjxl-dist-${_jxl_arch}")
        endforeach()
        list(APPEND JXL_DIST_HINTS "${THIRD_PARTY_DIR}/libjxl-dist")
    elseif(ANDROID)
        # Arch-suffixed committed dist (native/third_party/libjxl-dist-android-
        # ${ANDROID_ABI}), static like every other platform; the ONLY hint so a
        # host-built dist can never be linked into an NDK build (same rule as
        # the WIN32 branch below and cmake/heif.cmake's ANDROID branch).
        # ANDROID must come before any UNIX test: the NDK toolchain sets both.
        set(JXL_DIST_HINTS "${THIRD_PARTY_DIR}/libjxl-dist-android-${ANDROID_ABI}")
    elseif(WIN32)
        # Committed dist, for the same reason as heif-dist-windows:
        # no machine in this project can produce Windows binaries locally. It
        # is the ONLY hint -- letting the search fall through to a Mach-O dist
        # left behind by a developer would surface as a link error naming the
        # decoder rather than naming this mismatch.
        # Per-arch dist dir: CEYX_WINDOWS_DIST_SUFFIX is derived from the
        # compiler's target arch in cmake/heif.cmake (included before this
        # file); "windows" for x86_64 (historical path), "windows-arm64".
        if(NOT DEFINED CEYX_WINDOWS_DIST_SUFFIX)
            message(FATAL_ERROR "CEYX_WINDOWS_DIST_SUFFIX is undefined at cmake/jxl.cmake -- cmake/heif.cmake must be included first.")
        endif()
        set(JXL_DIST_HINTS "${THIRD_PARTY_DIR}/libjxl-dist-${CEYX_WINDOWS_DIST_SUFFIX}")
    endif()

    set(JXL_INCLUDE_HINTS "")
    set(JXL_LIB_HINTS "")
    foreach(_jxl_hint IN LISTS JXL_DIST_HINTS)
        list(APPEND JXL_INCLUDE_HINTS "${_jxl_hint}/include")
        list(APPEND JXL_LIB_HINTS "${_jxl_hint}/lib")
    endforeach()

    # NO_CMAKE_FIND_ROOT_PATH throughout: the NDK toolchain sets
    # CMAKE_FIND_ROOT_PATH_MODE_LIBRARY/_INCLUDE=ONLY, which confines every
    # find_* to the NDK sysroot even with HINTS + NO_DEFAULT_PATH (see
    # cmake/heif.cmake's find_path comment). A no-op on every other platform.
    # NO_DEFAULT_PATH throughout: a system libjxl must never be picked up
    # silently, for the App-Sandbox reason cmake/heif.cmake:58-61 records.
    find_path(CEYX_JXL_INCLUDE_DIR NAMES jxl/encode.h
              HINTS ${JXL_INCLUDE_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(CEYX_JXL_LIBRARY         NAMES jxl         HINTS ${JXL_LIB_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    # REQUIRED, not optional: libjxl.a leaves JxlGetDefaultCms undefined and
    # only libjxl_cms.a (built because this dist enables -DJPEGXL_ENABLE_SKCMS=ON)
    # defines it -- confirmed via `nm`: `U _JxlGetDefaultCms` in libjxl.a,
    # `T _JxlGetDefaultCms` only in libjxl_cms.a. Omitting this library link
    # would compile cleanly and fail only at final link time.
    find_library(CEYX_JXL_CMS_LIBRARY     NAMES jxl_cms     HINTS ${JXL_LIB_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(CEYX_JXL_THREADS_LIBRARY NAMES jxl_threads HINTS ${JXL_LIB_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(CEYX_HWY_LIBRARY         NAMES hwy         HINTS ${JXL_LIB_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(CEYX_BROTLIDEC_LIBRARY   NAMES brotlidec   HINTS ${JXL_LIB_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(CEYX_BROTLIENC_LIBRARY   NAMES brotlienc   HINTS ${JXL_LIB_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(CEYX_BROTLICOMMON_LIBRARY NAMES brotlicommon HINTS ${JXL_LIB_HINTS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)

    if(CEYX_JXL_INCLUDE_DIR AND CEYX_JXL_LIBRARY AND CEYX_JXL_CMS_LIBRARY
       AND CEYX_JXL_THREADS_LIBRARY
       AND CEYX_HWY_LIBRARY AND CEYX_BROTLIDEC_LIBRARY AND CEYX_BROTLIENC_LIBRARY
       AND CEYX_BROTLICOMMON_LIBRARY)
        target_include_directories(dng_decoder_native PRIVATE ${CEYX_JXL_INCLUDE_DIR})
        if(WIN32)
            # Windows-only: libjxl's public headers default to the DLL-consumer
            # mode (JXL_EXPORT expands to __declspec(dllimport)), because
            # upstream ships both a shared and this static build from the same
            # headers. The vendored dist here is static (module header above),
            # so the *_EXPORT macros must expand to nothing instead -- without
            # this, lld-link fails with "a relevant symbol is available in
            # jxl.lib but cannot be used because it is not an import library"
            # even though the archive and the symbol are both present. Scoped
            # to the consumer target only (not a global define) and to WIN32
            # only: macOS/Linux visibility defaults do not hit this failure
            # mode (no import-library concept there).
            target_compile_definitions(dng_decoder_native PRIVATE
                JXL_STATIC_DEFINE
                JXL_THREADS_STATIC_DEFINE
                JXL_CMS_STATIC_DEFINE)
        endif()
        # Order matters for static archives on ld: jxl before its dependencies,
        # jxl_cms right after jxl (it satisfies jxl's own undefined
        # JxlGetDefaultCms), brotlicommon last because both brotli halves
        # reference it.
        target_link_libraries(dng_decoder_native
            ${CEYX_JXL_LIBRARY}
            ${CEYX_JXL_CMS_LIBRARY}
            ${CEYX_JXL_THREADS_LIBRARY}
            ${CEYX_HWY_LIBRARY}
            ${CEYX_BROTLIENC_LIBRARY}
            ${CEYX_BROTLIDEC_LIBRARY}
            ${CEYX_BROTLICOMMON_LIBRARY})
        set(CEYX_JXL_ENABLED 1)
        message(STATUS "JXL: static ${CEYX_JXL_LIBRARY}")
    else()
        message(WARNING
            "JPEG XL disabled -- vendored dist not found.\n"
            "  searched under: ${JXL_DIST_HINTS}\n"
            "  jxl/encode.h  = '${CEYX_JXL_INCLUDE_DIR}'\n"
            "  libjxl        = '${CEYX_JXL_LIBRARY}'\n"
            "  libjxl_cms    = '${CEYX_JXL_CMS_LIBRARY}'\n"
            "  libjxl_threads= '${CEYX_JXL_THREADS_LIBRARY}'\n"
            "  libhwy        = '${CEYX_HWY_LIBRARY}'\n"
            "  brotli        = '${CEYX_BROTLIDEC_LIBRARY}' '${CEYX_BROTLIENC_LIBRARY}' '${CEYX_BROTLICOMMON_LIBRARY}'\n"
            "Run python3 native/scripts/build_deps.py fetch libjxl. Every other codec is "
            "unaffected; the JXL entries will return the unsupported code.")
    endif()
else()
    message(STATUS "JXL: disabled (CEYX_ENABLE_JXL=OFF)")
endif()

target_compile_definitions(dng_decoder_native PRIVATE
    CEYX_ENABLE_JXL=${CEYX_JXL_ENABLED})

endif() # NOT DNG_HOST_GENERATORS_ONLY
