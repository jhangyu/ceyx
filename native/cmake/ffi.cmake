# ffi.cmake - AOT/platform link wiring of the shipped C-ABI dylib
#
# Extracted verbatim from native/CMakeLists.txt (pre-split lines 823-936)
# by the 2026-08-25 Ceyx restructure. Included via
# include() (not add_subdirectory()) so variable scope and target resolution
# stay identical to the monolith.
# =============================================================================
# Link AOT artifacts and platform libraries into dng_decoder_native
# =============================================================================
if(NOT DNG_HOST_GENERATORS_ONLY)

target_include_directories(dng_decoder_native PUBLIC ${HALIDE_OUTPUT_DIR})

if(NOT DNG_CROSS_BUILD)
    # The always-linked AOT family is declared once in
    # halide_aot.cmake (DNG_PIPELINE_AOT_TARGETS), beside its link list. The
    # yuv420 variants and the fused pair are members of it, so a build that
    # links one half of a format pair links the other.
    add_dependencies(dng_decoder_native ${DNG_PIPELINE_AOT_TARGETS})
    if(DNG_STAGE4_SPLIT_KERNEL)
        add_dependencies(dng_decoder_native ${DNG_STAGE4_SPLIT_AOT_TARGETS})
    endif()
endif()

# Halide setup — We only need Halide::Runtime for AOT, but Halide::Halide is fine
# W6 M-4: libhalide_runtime.a is the standalone Halide runtime (Metal/Vulkan backend
# symbols: _halide_copy_to_device, _halide_malloc, _halide_metal_run, etc.).
# All AOT kernels use -no_runtime and link against libhalide_runtime.a.
target_include_directories(dng_decoder_native PUBLIC ${HALIDE_DIR}/include)

# W6 M-4 completion: Halide::Halide (host libHalide, 196MB shared lib) is no longer
# linked into dng_decoder_native. The standalone libhalide_runtime.a provides all AOT
# runtime symbols statically. Halide::Halide remains linked by generator executables
# and test targets that use the Halide host API directly.

# AOT artifacts (always linked — either freshly built or prebuilt). The list
# and its ORDER are declared once in halide_aot.cmake.
target_link_libraries(dng_decoder_native ${DNG_PIPELINE_AOT_LIBS})
# R2 sized decode: the pre-average scaled Stage4 kernel is dispatched by
# dng_render_halide.cpp on the non-split (macOS/Metal) branch only, so it is
# linked only there. The split branch dispatches its own scaled pair, which is
# a member of DNG_STAGE4_SPLIT_AOT_LIBS below.
# Its yuv420 sibling is linked in the SAME breath and under the same
# condition, deliberately — the family variable holds both.
if(NOT DNG_STAGE4_SPLIT_KERNEL)
    target_link_libraries(dng_decoder_native ${DNG_STAGE4_NONSPLIT_AOT_LIBS})
    if(NOT DNG_CROSS_BUILD)
        add_dependencies(dng_decoder_native ${DNG_STAGE4_NONSPLIT_AOT_TARGETS})
    endif()
endif()
# W7: link the split Stage4 kernel wherever it is generated (Vulkan targets).
if(DNG_STAGE4_SPLIT_KERNEL)
    target_link_libraries(dng_decoder_native ${DNG_STAGE4_SPLIT_AOT_LIBS})
    # Explicit on the library: dng_decoder_native is created in pipeline.cmake,
    # before halide_aot.cmake's add_compile_definitions() runs.
    target_compile_definitions(dng_decoder_native PRIVATE
        DNG_STAGE4_SPLIT_KERNEL=1)
endif()
if(APPLE)
    # Standing guard: every ceyx strong override of a weak Halide Metal runtime
    # symbol (queue pool, device copies, command-buffer failure reporting,
    # precompiled kernel libraries) is the definition this image links, and
    # Halide's runtime object still has the weak function it replaces, so a
    # Halide bump cannot silently drop one (scripts/check_metal_overrides.py).
    # Declared here, after halide_aot.cmake defines DNG_HALIDE_RUNTIME_OBJECT.
    add_custom_command(TARGET dng_decoder_native POST_BUILD
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_metal_overrides.py
                ${DNG_HALIDE_RUNTIME_OBJECT} $<TARGET_FILE:dng_decoder_native>
        COMMENT "Checking ceyx Metal runtime overrides are linked")
    # The Metal context override
    # (src/pipeline/dng_metal_context.cpp) is listed explicitly here, Apple-only,
    # so the queue pool's platform scope is visible in the build system and not
    # only in that TU's #if guard. pipeline.cmake's GLOB_RECURSE already picks the
    # file up on every platform and CMake de-duplicates identical absolute source
    # paths within a target, so this line documents scope and guarantees the TU is
    # present on Apple; it never causes a second compile. On non-Apple the TU's guard makes it
    # an empty object file, so Vulkan platforms are bit-for-bit untouched.
    target_sources(dng_decoder_native PRIVATE
        ${SRC_DIR}/pipeline/dng_metal_context.cpp)

    find_library(COREFOUNDATION_LIBRARY CoreFoundation)
    find_library(CORESERVICES_LIBRARY CoreServices)
    find_library(METAL_LIBRARY Metal)
    find_library(FOUNDATION_LIBRARY Foundation)
    target_link_libraries(dng_decoder_native
        ${COREFOUNDATION_LIBRARY}
        ${CORESERVICES_LIBRARY}
        ${METAL_LIBRARY}        # Required for Halide Metal GPU backend
        ${FOUNDATION_LIBRARY}   # Required for Halide Metal GPU backend
    )

    set_target_properties(dng_decoder_native PROPERTIES
        FRAMEWORK FALSE
        MACOSX_RPATH TRUE
    )
elseif(ANDROID)
    find_library(VULKAN_LIBRARY vulkan)
    if(NOT VULKAN_LIBRARY)
        message(FATAL_ERROR "Vulkan not found in NDK sysroot. Ensure ANDROID_PLATFORM >= android-29.")
    endif()
    find_library(LOG_LIBRARY log)
    target_link_libraries(dng_decoder_native ${VULKAN_LIBRARY} ${LOG_LIBRARY})
elseif(WIN32)
    # W8 (2026-08-21, Windows port): the Halide Vulkan runtime resolves its
    # entry points against the loader import library. The Vulkan SDK installer
    # sets VULKAN_SDK; -DDNG_VULKAN_LIB=<path to vulkan-1.lib> overrides it.
    set(DNG_VULKAN_LIB "" CACHE FILEPATH
        "Path to vulkan-1.lib (defaults to $ENV{VULKAN_SDK}/Lib/vulkan-1.lib)")
    if(NOT DNG_VULKAN_LIB)
        find_library(VULKAN_LIBRARY
            NAMES vulkan-1
            HINTS "$ENV{VULKAN_SDK}/Lib" "$ENV{VULKAN_SDK}/Lib32")
        if(NOT VULKAN_LIBRARY)
            message(FATAL_ERROR
                "vulkan-1.lib not found. Install the LunarG Vulkan SDK (so that "
                "VULKAN_SDK is set) or pass -DDNG_VULKAN_LIB=<path/to/vulkan-1.lib>. "
                "There is no CPU fallback route in this pipeline.")
        endif()
    else()
        set(VULKAN_LIBRARY "${DNG_VULKAN_LIB}")
    endif()
    message(STATUS "Linking Vulkan loader: ${VULKAN_LIBRARY}")
    target_link_libraries(dng_decoder_native ${VULKAN_LIBRARY})
    # The GPU device selector (src/pipeline/vulkan_device_selection.cpp) includes
    # <vulkan/vulkan.h> for types; the SDK's Include dir is not on the MSVC/
    # clang-cl default path (Android's NDK sysroot and Linux's /usr/include
    # are). Directory-scoped too, so the test targets compiling that TU below
    # see it.
    find_path(DNG_VULKAN_INCLUDE_DIR vulkan/vulkan.h HINTS "$ENV{VULKAN_SDK}/Include")
    if(NOT DNG_VULKAN_INCLUDE_DIR)
        message(FATAL_ERROR "vulkan/vulkan.h not found. Install the LunarG Vulkan SDK "
                            "(so that VULKAN_SDK is set) or pass -DDNG_VULKAN_INCLUDE_DIR=<dir>.")
    endif()
    target_include_directories(dng_decoder_native PRIVATE ${DNG_VULKAN_INCLUDE_DIR})
    include_directories(${DNG_VULKAN_INCLUDE_DIR})
elseif(UNIX AND NOT APPLE)
    # Linux port (2026-08-28, D4): the Halide Vulkan runtime dlopen's
    # libvulkan.so.1 at runtime (halide_runtime_fork/upstream/vulkan_interface.h),
    # so this branch deliberately does NOT link a Vulkan loader — a link-time
    # Vulkan dependency would be both unnecessary and a build-environment
    # regression. Build-time requirement: the Vulkan HEADERS in /usr/include
    # (libvulkan-dev, installed by linux_build.yml), included by the GPU device
    # selector in src/pipeline/vulkan_device_selection.cpp for types only; it resolves
    # every Vulkan function through the same runtime loader. The runtime prerequisite is a Vulkan ICD on host
    # (libvulkan1 + a driver such as mesa-vulkan-drivers). We link only libdl (for
    # the runtime's dlopen) and pthreads. Branch is UNIX AND NOT APPLE, never bare
    # UNIX, because in CMake APPLE implies UNIX (R5).
    find_package(Threads REQUIRED)
    target_link_libraries(dng_decoder_native ${CMAKE_DL_LIBS} Threads::Threads)

    # $ORIGIN rpath (task #18, 2026-09-01): dng_decoder_native.so dynamically
    # links libheif.so.1/libde265.so.0 (see cmake/heif.cmake's POST_BUILD
    # staging in this same UNIX-AND-NOT-APPLE family). Without this, CMake's
    # default build-tree RPATH bakes in the ABSOLUTE build-machine path to
    # native/third_party/heif-dist-linux/lib -- which resolves fine for the
    # in-tree `ldd`/CI verify step (surfacing no failure there) but is
    # meaningless once the .so is copied elsewhere (plugin/linux/Libraries,
    # a Halcyon app bundle, a release tarball): the loader looks for a path
    # that only ever existed on the CI runner. BUILD_RPATH_USE_ORIGIN +
    # INSTALL_RPATH "$ORIGIN" makes the recorded RPATH relative to wherever
    # the .so itself ends up, so a sibling libheif.so.1/libde265.so.0 staged
    # next to it (same directory) is always found, mirroring the intent of
    # the APPLE branch's @rpath/@loader_path pair and the WIN32 branch's
    # directory-relative DLL search order.
    set_target_properties(dng_decoder_native PROPERTIES
        BUILD_RPATH_USE_ORIGIN TRUE
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "$ORIGIN"
        INSTALL_RPATH_USE_LINK_PATH FALSE
    )

    # Size fix (2026-08-29): the Linux .so came out at 22.7MB vs ~6MB elsewhere.
    # Measured on the CI artifact (run 33186830473): .debug_* = 16.78MB = 74% of
    # the file, dominated by .debug_gnu_pubnames/pubtypes; .symtab is already
    # absent and .dynsym+.dynstr is only 1.2%, so neither stripping symbols nor
    # hidden visibility is the lever. No `-g` exists anywhere in this tree — the
    # DWARF rides in from prebuilt static inputs (the vendored Halide dist still
    # carries its build bot's paths). This is a linker-behaviour difference, not
    # a flag difference: ELF ld copies each input's .debug_* into the .so, while
    # macOS ld leaves DWARF in the .o files (dsymutil collects it) and MSVC puts
    # it in a PDB. --strip-debug drops only the debug sections, so the dynamic
    # symbol table (and thus the FFI export surface) is untouched. Release only,
    # so a local RelWithDebInfo/Debug build stays debuggable.
    target_link_options(dng_decoder_native PRIVATE
        $<$<CONFIG:Release>:-Wl,--strip-debug>)

    # Static C++ runtime (user ruling 2026-11-22): libstdc++/libgcc are linked in
    # so the .so needs no GLIBCXX/CXXABI version from the system, and
    # --exclude-libs keeps the archive symbols of the C++ runtime out of the
    # dynamic symbol table, so nothing leaks into the host process (limited to
    # these archives: Halide's runtime archive must stay visible, AC-L3). The
    # version script does the same for the std:: template instantiations that
    # our own objects compile in (the archive switch cannot reach those).
    set(CEYX_LINUX_HIDE_CXX_RUNTIME_MAP "${CMAKE_CURRENT_LIST_DIR}/linux_hide_cxx_runtime.map")
    target_link_options(dng_decoder_native PRIVATE
        -static-libstdc++ -static-libgcc LINKER:--exclude-libs,libstdc++.a:libsupc++.a:libgcc.a:libgcc_eh.a
        "LINKER:--version-script=${CEYX_LINUX_HIDE_CXX_RUNTIME_MAP}")
    set_property(TARGET dng_decoder_native APPEND PROPERTY
        LINK_DEPENDS "${CEYX_LINUX_HIDE_CXX_RUNTIME_MAP}")
endif()

# Re-guard (split mechanics): the enclosing `if(NOT DNG_HOST_GENERATORS_ONLY)`
# opened above is closed here and re-opened at the top of tests_early.cmake, because
# CMake requires flow-control blocks to balance within one file. The condition
# is unchanged in between, so execution is identical to the monolith.
endif() # NOT DNG_HOST_GENERATORS_ONLY (continued in tests_early.cmake)
