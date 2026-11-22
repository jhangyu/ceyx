# generators.cmake - Halide find_package and the generator executables
#
# Extracted verbatim from native/CMakeLists.txt (pre-split lines 404-569)
# by the 2026-08-25 Ceyx restructure. Included via
# include() (not add_subdirectory()) so variable scope and target resolution
# stay identical to the monolith.
# In cross-build mode, skip Halide find_package and all generator targets.
# We only need Halide headers for AOT-generated .h includes.
if(NOT DNG_CROSS_BUILD)
    # Generator sources live in
    # native/generators/ (build-time-only tools, never shipped). GEN_DIR points the add_executable() calls below there; the
    # generators still #include "dng_halide_utils.h" from the same directory.
    set(GEN_DIR ${CMAKE_CURRENT_SOURCE_DIR}/generators)
    list(APPEND CMAKE_PREFIX_PATH ${HALIDE_DIR})
    # The wheel's library dir is lib/ or lib64/ (aarch64 manylinux): locate the
    # package config instead of relying on CMake's lib64 search heuristics
    # (scripts/deps/fetch_halide.py halide_config_path does the same).
    file(GLOB _halide_config_files "${HALIDE_DIR}/lib*/cmake/Halide/HalideConfig.cmake")
    list(LENGTH _halide_config_files _halide_config_count)
    if(NOT _halide_config_count EQUAL 1)
        message(FATAL_ERROR "expected exactly one ${HALIDE_DIR}/lib*/cmake/Halide/HalideConfig.cmake, found ${_halide_config_count}: '${_halide_config_files}'")
    endif()
    list(GET _halide_config_files 0 _halide_config_file)
    get_filename_component(Halide_DIR "${_halide_config_file}" DIRECTORY)
    # find_package(ZLIB), called
    # from inside the RawSpeed3 subdirectory further below (deliberately
    # placed after this find_package(Halide) call within THIS configure),
    # always caches its find results (ZLIB_INCLUDE_DIR, ZLIB_LIBRARY_DEBUG,
    # ZLIB_LIBRARY_RELEASE, ...) -- find_package() caching is unconditional
    # CMake behavior, unrelated to the CACHE/FORCE choices made further
    # below in the generic-RAW block. On the *next* configure, those
    # entries are already present in CMakeCache.txt when find_package(Halide)
    # runs here, i.e. BEFORE RawSpeed3 gets to run again -- reproducing the
    # exact undefined `_uncompress` AOT-generator link failure that placing
    # RawSpeed3's add_subdirectory() after this find_package(Halide) call
    # was meant to avoid (see comment above; mechanically reproduced this
    # round via a reconfigure-in-place proof). Force a clean zlib cache
    # slate immediately before every find_package(Halide) call, fresh
    # configure or not, so Halide always resolves zlib the same way a
    # fresh build dir would.
    foreach(_dng_zlib_cache_var
            ZLIB_INCLUDE_DIR ZLIB_LIBRARY ZLIB_LIBRARY_DEBUG ZLIB_LIBRARY_RELEASE
            ZLIB_FOUND FIND_PACKAGE_MESSAGE_DETAILS_ZLIB)
        unset(${_dng_zlib_cache_var} CACHE)
    endforeach()
    # COMPONENTS shared (not the bare form): HalideConfig.cmake defaults to
    # requiring the optional PNG/JPEG components when none are named, which
    # hard-fails configure on machines without system libpng/libjpeg even
    # though nothing in this project uses Halide's PNG/JPEG image-IO helpers.
    # `shared` because the vendored halide-bin wheel ships only the shared
    # libHalide (Halide 22 known components: JIT Python PNG JPEG static shared).
    find_package(Halide REQUIRED COMPONENTS shared)

    # W6 M-4: DngHalideGenerator.cpp (legacy dng_pipeline all-in-one kernel) archived.
    # The standalone libhalide_runtime.a below replaces its runtime-anchor role.
    # Source retained in src/ for reference; not compiled.

    if(WIN32)
        # The prebuilt Halide v22.1.0 Windows distribution ships /MD (dynamic CRT)
        # libs, but the windows-vulkan preset forces /MT (static CRT, see the
        # CMP0091 comment at the top of this file) for the shipped artifact.
        # lld-link's /failifmismatch rejects linking MT objects against an MD
        # lib, so give the generator executables below (build-time-only tools,
        # never shipped) /MD to match Halide_GenGen.lib/Halide.lib, then
        # restore /MT afterwards for dng_decoder_native and everything else.
        set(DNG_SAVED_MSVC_RUNTIME_LIBRARY ${CMAKE_MSVC_RUNTIME_LIBRARY})
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
    endif()

    # Root cause of the zlib link failures: HalideConfig.cmake never resolves
    # zlib for the plain `Halide` component (its INTERFACE_LINK_LIBRARIES hold
    # empty LINK_ONLY entries). On Linux the Halide target resolves to the
    # static libHalide.a, which pulls in LLVM's Compression.cpp.o/CRC.cpp.o
    # (compressBound/compress2/uncompress/crc32). Listing ZLIB::ZLIB on each
    # generator put libz BEFORE libHalide.a on the link line, and Ubuntu's ld
    # (--as-needed by default) dropped it, leaving those references undefined.
    # Making zlib a dependency of Halide::Halide itself (static or shared,
    # whichever the platform loads) orders libz AFTER the Halide library for
    # every consumer (generators and test binaries).
    target_link_libraries(Halide::Halide INTERFACE ZLIB::ZLIB)

    add_executable(rectilinear_warp_generator ${GEN_DIR}/RectilinearWarpGenerator.cpp)
    target_include_directories(rectilinear_warp_generator PRIVATE ${INC_DIR} ${GEN_DIR})
    target_link_libraries(rectilinear_warp_generator PRIVATE Halide::Generator)

    add_executable(dng_demosaic_generator ${GEN_DIR}/DngDemosaicGenerator.cpp)
    target_include_directories(dng_demosaic_generator PRIVATE ${INC_DIR} ${GEN_DIR})
    target_link_libraries(dng_demosaic_generator PRIVATE Halide::Generator)

    # Fused normalize + Bayer demosaic generator for the generic RAW
    # route. New generator on purpose: dng_demosaic_bilinear's AOT output is a
    # pinned regression artifact and the DNG route must not normalize twice.
    add_executable(raw_bayer_demosaic_generator ${GEN_DIR}/RawBayerDemosaicGenerator.cpp)
    target_include_directories(raw_bayer_demosaic_generator PRIVATE ${INC_DIR} ${SRC_DIR} ${GEN_DIR})
    target_link_libraries(raw_bayer_demosaic_generator PRIVATE Halide::Generator)

    # Fused Bayer demosaic + Stage-4 render generator (single
    # dispatch, no materialised intermediate; shares the Stage-4 colour
    # arithmetic via dng_render_stage4_expr.h).
    add_executable(raw_bayer_fused_render_generator ${GEN_DIR}/RawBayerFusedRenderGenerator.cpp)
    target_include_directories(raw_bayer_fused_render_generator PRIVATE ${INC_DIR} ${SRC_DIR} ${GEN_DIR})
    target_link_libraries(raw_bayer_fused_render_generator PRIVATE Halide::Generator)

    # X-Trans fusion (2026-10-02): fused X-Trans demosaic + Stage-4 render
    # generator, sibling of raw_bayer_fused_render_generator above (same
    # colour body via dng_render_stage4_expr.h, same demosaic body as
    # raw_xtrans_demosaic via dng_halide_utils.h).
    add_executable(raw_xtrans_fused_render_generator ${GEN_DIR}/RawXTransFusedRenderGenerator.cpp)
    target_include_directories(raw_xtrans_fused_render_generator PRIVATE ${INC_DIR} ${SRC_DIR} ${GEN_DIR})
    target_link_libraries(raw_xtrans_fused_render_generator PRIVATE Halide::Generator)

    # Foveon fusion (2026-10-02): fused X3F linear-RGB normalize + Stage-4
    # render generator. One executable emits both the rgba8 and the yuv420
    # entry via -g/-f, exactly like raw_bayer_fused_render_generator.
    add_executable(raw_linear_rgb_fused_render_generator ${GEN_DIR}/RawLinearRgbFusedRenderGenerator.cpp)
    target_include_directories(raw_linear_rgb_fused_render_generator PRIVATE ${INC_DIR} ${SRC_DIR} ${GEN_DIR})
    target_link_libraries(raw_linear_rgb_fused_render_generator PRIVATE Halide::Generator)

    # Fused normalize + X-Trans 6x6 demosaic generator for the
    # generic RAW route. Separate kernel from the Bayer one: the CFA is a
    # runtime 6x6 buffer, not a 2x2 phase pair.
    add_executable(raw_xtrans_demosaic_generator ${GEN_DIR}/RawXTransDemosaicGenerator.cpp)
    target_include_directories(raw_xtrans_demosaic_generator PRIVATE ${INC_DIR} ${SRC_DIR} ${GEN_DIR})
    target_link_libraries(raw_xtrans_demosaic_generator PRIVATE Halide::Generator)

    # Normalize-only pre-pass for the generic-RAW linear-RGB (Foveon
    # X3F) route. No demosaic, no neighbourhood access -- see the class
    # comment in RawLinearRgbNormalizeGenerator.cpp.
    add_executable(raw_linear_rgb_normalize_generator ${GEN_DIR}/RawLinearRgbNormalizeGenerator.cpp)
    target_include_directories(raw_linear_rgb_normalize_generator PRIVATE ${INC_DIR} ${SRC_DIR} ${GEN_DIR})
    target_link_libraries(raw_linear_rgb_normalize_generator PRIVATE Halide::Generator)

    add_executable(dng_demosaic_warp_generator ${GEN_DIR}/DngDemosaicWarpGenerator.cpp)
    target_include_directories(dng_demosaic_warp_generator PRIVATE ${INC_DIR} ${GEN_DIR})
    target_link_libraries(dng_demosaic_warp_generator PRIVATE Halide::Generator)

    add_executable(dng_render_generator ${GEN_DIR}/DngRenderGenerator.cpp)
    target_include_directories(dng_render_generator PRIVATE ${INC_DIR} ${GEN_DIR})
    target_link_libraries(dng_render_generator PRIVATE Halide::Generator)

    # MapPolynomial AOT generator (Stage 2 OpcodeList2 GPU).
    add_executable(dng_opcode_polynomial_generator
        ${GEN_DIR}/DngOpcodePolynomialGenerator.cpp)
    target_include_directories(dng_opcode_polynomial_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_polynomial_generator PRIVATE Halide::Generator)

    # GPU opcode families (src/pipeline/dng_opcode_gpu_kinds.h).
    add_executable(dng_opcode_lut16_generator ${GEN_DIR}/DngOpcodeLut16Generator.cpp)
    target_include_directories(dng_opcode_lut16_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_lut16_generator PRIVATE Halide::Generator)

    add_executable(dng_opcode_rowcol_generator ${GEN_DIR}/DngOpcodeRowColGenerator.cpp)
    target_include_directories(dng_opcode_rowcol_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_rowcol_generator PRIVATE Halide::Generator)

    add_executable(dng_opcode_gainmap_generator ${GEN_DIR}/DngOpcodeGainMapGenerator.cpp)
    target_include_directories(dng_opcode_gainmap_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_gainmap_generator PRIVATE Halide::Generator)

    add_executable(dng_opcode_vignette_generator ${GEN_DIR}/DngOpcodeVignetteGenerator.cpp)
    target_include_directories(dng_opcode_vignette_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_vignette_generator PRIVATE Halide::Generator)

    add_executable(dng_opcode_trim_copy_generator ${GEN_DIR}/DngOpcodeTrimCopyGenerator.cpp)
    target_include_directories(dng_opcode_trim_copy_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_trim_copy_generator PRIVATE Halide::Generator)

    add_executable(dng_opcode_bad_pixels_constant_generator
        ${GEN_DIR}/DngOpcodeBadPixelsConstantGenerator.cpp)
    target_include_directories(dng_opcode_bad_pixels_constant_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_bad_pixels_constant_generator PRIVATE Halide::Generator)
    add_executable(dng_opcode_bad_pixels_list_generator
        ${GEN_DIR}/DngOpcodeBadPixelsListGenerator.cpp)
    target_include_directories(dng_opcode_bad_pixels_list_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_bad_pixels_list_generator PRIVATE Halide::Generator)

    add_executable(dng_warp_fisheye_generator ${GEN_DIR}/DngWarpFisheyeGenerator.cpp)
    target_include_directories(dng_warp_fisheye_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_warp_fisheye_generator PRIVATE Halide::Generator)

    # Stage 2 linearize (linearization table, black, white, clamp, active-area crop).
    add_executable(dng_linearize_generator ${GEN_DIR}/DngLinearizeGenerator.cpp)
    target_include_directories(dng_linearize_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_linearize_generator PRIVATE Halide::Generator)

    add_executable(dng_opcode_polynomial3_generator
        ${GEN_DIR}/DngOpcodePolynomial3Generator.cpp)
    target_include_directories(dng_opcode_polynomial3_generator PRIVATE ${GEN_DIR})
    target_link_libraries(dng_opcode_polynomial3_generator PRIVATE Halide::Generator)

    if(WIN32)
        set(CMAKE_MSVC_RUNTIME_LIBRARY ${DNG_SAVED_MSVC_RUNTIME_LIBRARY})

        # The Halide v22.1.0 Windows distribution ships shared-only CMake targets
        # (no Halide-static-targets.cmake), so Halide::Generator resolves to an
        # import lib and the generators need Halide.dll at *run* time. The AOT
        # custom commands below run them from the build tree, where the DLL is
        # neither on PATH nor beside the .exe, so they die with
        # STATUS_DLL_NOT_FOUND (0xC0000135). Stage the DLL beside them once via
        # a single target every generator depends on; a per-generator POST_BUILD
        # copy would have parallel ninja jobs writing the same file at once.
        set(DNG_STAGED_HALIDE_DLL ${CMAKE_CURRENT_BINARY_DIR}/Halide.dll)
        add_custom_command(
            OUTPUT ${DNG_STAGED_HALIDE_DLL}
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:Halide::Halide> ${DNG_STAGED_HALIDE_DLL}
            DEPENDS $<TARGET_FILE:Halide::Halide>
            COMMENT "Staging Halide.dll next to the Halide generators..."
        )
        add_custom_target(dng_stage_halide_dll DEPENDS ${DNG_STAGED_HALIDE_DLL})

        # DERIVED, not hand-maintained.
        #
        # This list previously named its nine generators literally. That is a
        # duplicate of the add_executable() calls above, and it drifted: the
        # fused generator added later was absent from it. The consequence was
        # invisible on macOS and Linux and would have broken only WINDOWS --
        # the generator would build, then fail to RUN for want of a staged
        # Halide.dll, taking its AOT custom command down with it. The same
        # silent-on-N-platforms shape has bitten this repo before with
        # hand-maintained product lists.
        #
        # Deriving from the buildsystem's own targets means a generator added
        # in future is covered automatically, with no second place to remember.
        get_property(_dng_dir_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
        set(DNG_HALIDE_GENERATORS "")
        foreach(_dng_target IN LISTS _dng_dir_targets)
            if(_dng_target MATCHES "_generator$")
                list(APPEND DNG_HALIDE_GENERATORS ${_dng_target})
            endif()
        endforeach()
        # A derived list that silently derives NOTHING is worse than the literal
        # one it replaced, so refuse to configure rather than stage zero DLLs.
        list(LENGTH DNG_HALIDE_GENERATORS _dng_generator_count)
        if(_dng_generator_count EQUAL 0)
            message(FATAL_ERROR
                "DNG_HALIDE_GENERATORS derived empty: no *_generator targets "
                "found in this directory. Without the staged Halide.dll every "
                "generator fails at run time on Windows.")
        endif()
        message(STATUS
            "DNG Halide generators staged with Halide.dll (derived): "
            "${_dng_generator_count} -> ${DNG_HALIDE_GENERATORS}")
        foreach(_dng_gen IN LISTS DNG_HALIDE_GENERATORS)
            add_dependencies(${_dng_gen} dng_stage_halide_dll)
        endforeach()
    endif()

endif() # NOT DNG_CROSS_BUILD
