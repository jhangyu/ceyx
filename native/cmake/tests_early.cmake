# tests_early.cmake - Android cross-build tests and host test targets (part 1)
#
# Extracted verbatim from native/CMakeLists.txt. Included via
# include() (not add_subdirectory()) so variable scope and target resolution
# stay identical to the monolith.

# Re-guard (split mechanics): continuation of the `if(NOT DNG_HOST_GENERATORS_ONLY)`
# block that ffi.cmake had to close at its end; see the note there.
if(NOT DNG_HOST_GENERATORS_ONLY)

# =============================================================================
# ONE declaration of what a statically
# linked pipeline test compiles and links.
#
# Several test executables compile the DNG pipeline sources directly instead
# of linking dng_decoder_native (the note at test_concurrent_decode says
# why that shape exists). Each used to carry a hand-copied source list and a
# hand-copied link block; drift between those copies already invalidated one
# run of evidence. The lists and the link sequence now live here once.
#
# The link helpers are FUNCTIONS, not an INTERFACE library, on purpose: they
# issue the same target_link_libraries()/add_dependencies() calls in the same
# order the copies did, so every link line is byte-identical by construction.
# Static archive order decides which duplicate symbol wins (see the Vulkan
# fork note in the Android block), so never reorder these lists.
#
# Deliberately NOT routed through the helpers:
#   test_concurrent_decode sources - literal list kept: its object order puts
#       dng_metal_context.cpp/dng_copy_lock.cpp third/fourth, and object order
#       can change static-initializer order. (Its link block uses the helper.)
#   test_sized_decode - #includes dng_render_halide.cpp instead of compiling
#       it, and links the pre-average pair at a different position.
# =============================================================================
set(CEYX_PIPELINE_STATIC_SOURCES
    src/pipeline/dng_pipeline.cpp
    src/pipeline/dng_halide_device.cpp
    src/pipeline/gpu_capability.cpp
    src/pipeline/dng_opcodelist2_halide.cpp
    src/pipeline/dng_mosaic_halide.cpp
    src/pipeline/dng_warp_halide.cpp
    src/pipeline/dng_render_halide.cpp
    # C3 param cache (plan 2026-09-11): dng_render_halide.cpp references the
    # render-parameter upload cache, whose Metal body needs the shared device
    # handle from dng_metal_context.cpp (production context).
    src/pipeline/render_parameter_upload_cache.cpp
    src/pipeline/raw_persistent_device_arena.cpp
    src/pipeline/dng_metal_context.cpp
    src/pipeline/gpu_host_memory.cpp
    src/pipeline/gpu_transfer_counters.cpp)

# Sources of the multi-case kernel test executable (host ceyx_kernel_tests in
# tests.cmake, ceyx_kernel_tests_android below): one list for every platform.
set(CEYX_KERNEL_TEST_SOURCES
    tests/ceyx_kernel_tests.cpp
    tests/test_cfa_phase.cpp
    tests/test_raw_bayer_kernel.cpp
    tests/test_raw_xtrans_kernel.cpp
    tests/test_raw_linear_rgb_kernel.cpp
    src/pipeline/dng_mosaic_halide.cpp
    src/pipeline/raw_demosaic_reference.cpp)

# Host helper. Keyword-less target_link_libraries() signature, because
# test_concurrent_decode receives further keyword-less calls later (generic-RAW
# block) and CMake forbids mixing the plain and PRIVATE forms on one target.
function(ceyx_link_pipeline_static target)
    if(DNG_USE_LIBJPEG)
        target_link_libraries(${target} dng_sdk Halide::Halide halide_runtime ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/rectilinear_warp${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3${DNG_AOT_LIB_EXT} ${JPEG_LIBRARIES})
    else()
        target_link_libraries(${target} dng_sdk Halide::Halide halide_runtime ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/rectilinear_warp${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3${DNG_AOT_LIB_EXT})
    endif()
    # R2 sized decode: a target compiling dng_render_halide.cpp needs the
    # scaled kernel the sized dispatch calls (non-split branch only).
    if(NOT DNG_STAGE4_SPLIT_KERNEL)
        target_link_libraries(${target} ${DNG_STAGE4_NONSPLIT_AOT_LIBS})
        add_dependencies(${target} ${DNG_STAGE4_NONSPLIT_AOT_TARGETS})
    endif()
    add_dependencies(${target} halide_runtime_target)
    add_dependencies(${target} dng_demosaic_aot_target)
    add_dependencies(${target} dng_demosaic_warp_aot_target)
    add_dependencies(${target} dng_warp_aot_target)
    add_dependencies(${target} dng_render_aot_target)
    add_dependencies(${target} dng_opcode_polynomial_aot_target)
    add_dependencies(${target} dng_opcode_polynomial3_aot_target)
    # dng_render_halide.cpp dispatches the fused
    # Bayer pair and the yuv420 Stage-4 variant, so every target compiling it
    # links them, exactly as ffi.cmake does for the shipping library.
    target_link_libraries(${target}
        ${DNG_FUSED_BAYER_AOT_LIBS}
        ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT})
    if(TARGET raw_bayer_fused_render_aot_target)
        add_dependencies(${target} ${DNG_FUSED_BAYER_AOT_TARGETS})
        add_dependencies(${target} dng_render_yuv420_aot_target)
    endif()
    # The split branch of dng_render_halide.cpp calls
    # dng_render_stage4_split(), so split-kernel builds link that pair here
    # too, mirroring ffi.cmake.
    if(DNG_STAGE4_SPLIT_KERNEL)
        target_link_libraries(${target} ${DNG_STAGE4_SPLIT_AOT_LIBS})
        add_dependencies(${target} ${DNG_STAGE4_SPLIT_AOT_TARGETS})
    endif()
    if(APPLE)
        target_link_libraries(${target} ${COREFOUNDATION_LIBRARY} ${CORESERVICES_LIBRARY} ${METAL_LIBRARY} ${FOUNDATION_LIBRARY})
    endif()
    if(DNG_LINUX_TEST_LIBS)
        target_link_libraries(${target} ${DNG_LINUX_TEST_LIBS})
    endif()
endfunction()

# Android cross-build test binary for ADB.
# Full host test targets stay under the NOT DNG_CROSS_BUILD block below.
if(ANDROID AND DNG_CROSS_BUILD)
    # Links the shipped .so (it exports the pipeline and DNG SDK symbols on
    # Android). A statically linked copy aborted at exit on Mali: the Halide
    # Vulkan runtime destructor ran after the driver's own statics were gone.
    add_executable(test_decode_android tests/test_decode.cpp)
    target_include_directories(test_decode_android PRIVATE
        ${INC_DIR}
        ${SRC_DIR}
        # test_decode.cpp includes "concurrent_dng_host.h" unqualified, so the
        # pipeline dir must be on the path here exactly as it is for the host
        # test_decode target below.
        ${SRC_DIR}/pipeline
        ${DNG_SDK_DIR}
        ${HALIDE_OUTPUT_DIR}
        ${HALIDE_DIR}/include)
    target_link_libraries(test_decode_android PRIVATE
        dng_decoder_native
        ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_probe${DNG_AOT_LIB_EXT})

    # Measurement: Android cross-build of the production C ABI harness.
    # Drives dng_decoder_warmup_for_size, ceyx_probe_output_size and
    # ceyx_decode_into_buffer (the device-handoff path that
    # test_decode_android bypasses). Lets us measure whether device
    # handoff actually triggers and what [Stage4-Perf] FromDevice: reports.
    # Measurement-only target; no kernel / device-ownership code is touched.
    # Links the shipped .so, like the host dng_ffi_harness.
    add_executable(dng_ffi_harness_android tests/dng_ffi_harness.cpp)
    target_include_directories(dng_ffi_harness_android PRIVATE ${INC_DIR})
    target_link_libraries(dng_ffi_harness_android PRIVATE dng_decoder_native)

    # Android cross-build of the device-handoff
    # PSNR gate (Stage3->Stage4 device-dirty handoff vs host-copy fallback), mirroring
    # dng_ffi_harness_android above but for tests/test_device_handoff.cpp. Uses the
    # Android/Vulkan Stage4 AOT variant (dng_render_stage4_split.a), not the Metal
    # one linked by the macOS-only test_device_handoff target below.
    # Links the shipped .so, which exports dng_pipeline_decode_to_rgb on Android.
    add_executable(test_device_handoff_android tests/test_device_handoff.cpp)
    target_include_directories(test_device_handoff_android PRIVATE
        ${INC_DIR}
        ${SRC_DIR}
        ${DNG_SDK_DIR}
        ${HALIDE_OUTPUT_DIR}
        ${HALIDE_DIR}/include)
    target_link_libraries(test_device_handoff_android PRIVATE dng_decoder_native)

    # Android cross-build of ceyx_kernel_tests (the host target in tests.cmake),
    # from the same CEYX_KERNEL_TEST_SOURCES, so the kernel oracles cannot drift
    # between platforms. Run on a Vulkan device it rules the v21
    # materialized-producer channel-collapse defect
    # (DngRenderGenerator.cpp:526-530) in or out for the staged producer of
    # RawBayerDemosaicGenerator.
    add_executable(ceyx_kernel_tests_android ${CEYX_KERNEL_TEST_SOURCES})
    target_include_directories(ceyx_kernel_tests_android PRIVATE
        ${INC_DIR}
        ${SRC_DIR}
        ${DNG_SDK_DIR}
        ${HALIDE_OUTPUT_DIR}
        ${HALIDE_DIR}/include)
    # A Vulkan target must produce a device allocation; assert it rather than
    # letting a silent CPU fallback pass as a Vulkan green.
    target_compile_definitions(ceyx_kernel_tests_android PRIVATE
        DNG_EXPECT_GPU_DEVICE=1)
    target_link_libraries(ceyx_kernel_tests_android PRIVATE
        dng_sdk
        halide_runtime
        ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT}
        ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT}
        ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT}
        ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT}
        ${VULKAN_LIBRARY}
        ${LOG_LIBRARY})

    # Android twin of the host test_stage4_oriented (tests.cmake): same
    # sources, same link shape (the shipped .so), so the orientation gate runs
    # against the split Stage4 family on a Vulkan device.
    add_executable(test_stage4_oriented_android tests/test_stage4_oriented.cpp
        tests/oracle/ceyx_orient_oracle.cpp)
    target_include_directories(test_stage4_oriented_android PRIVATE
        ${INC_DIR} ${SRC_DIR} ${DNG_SDK_DIR} ${HALIDE_OUTPUT_DIR} ${HALIDE_DIR}/include)
    target_link_libraries(test_stage4_oriented_android PRIVATE dng_decoder_native)
    add_dependencies(test_stage4_oriented_android dng_decoder_native)

    # Android
    # cross-build of the same probe_concurrent_raw.cpp driver already used for
    # the Metal 1-vs-N-client wall-clock measurement (host target at line
    # ~1793 below, host-only guard). No source-file changes -- identical
    # sources, linked against the shipped dng_decoder_native SHARED lib
    # exactly like the host target does, so the on-device binary drives the
    # same production FFI entry (raw_pipeline_decode_file_into) as the .so
    # already pushed to jniLibs. Coarse-grained (whole-decode wall_ms) only:
    # this device has no per-kernel Vulkan timing (raw_gpu_timing_probe.cpp's
    # CEYX_GPU_TIMING is Metal-only, stubbed to "disabled" off-Apple).
    add_executable(probe_concurrent_raw_android tests/probe_concurrent_raw.cpp)
    target_include_directories(probe_concurrent_raw_android PRIVATE ${INC_DIR})
    target_link_libraries(probe_concurrent_raw_android PRIVATE dng_decoder_native)
    add_dependencies(probe_concurrent_raw_android dng_decoder_native)

    # On-device leg of the yuv420 output suite: Android cross-build
    # of the SAME tests/test_stage4_yuv420_output.cpp the host target below
    # builds. No source-file change -- identical sources, linked against the
    # shipped dng_decoder_native SHARED lib exactly as the host target does, so
    # a Metal/Vulkan comparison cannot drift because the two binaries were
    # built from different code. The suite self-labels its arm via host_arm(),
    # which reports the split (Vulkan) arm automatically under
    # DNG_STAGE4_SPLIT_KERNEL, so the on-device artifact is self-describing.
    # libjpeg: Y4a compresses with libjpeg-turbo directly, and the Android
    # branch of third_party.cmake builds the vendored jpeg-static, so
    # ${JPEG_LIBRARIES} resolves here exactly as it does for the host target.
    add_executable(test_stage4_yuv420_output_android
        tests/test_stage4_yuv420_output.cpp)
    target_include_directories(test_stage4_yuv420_output_android PRIVATE
        ${INC_DIR}
        ${SRC_DIR}
        ${DNG_SDK_DIR}
        ${HALIDE_OUTPUT_DIR}
        ${HALIDE_DIR}/include
        ${JPEG_INCLUDE_DIRS})
    target_link_libraries(test_stage4_yuv420_output_android PRIVATE
        dng_decoder_native
        ${JPEG_LIBRARIES}
        ${LOG_LIBRARY})
    # host_arm() and Y1's golden-literal SCOPING both key off
    # DNG_STAGE4_SPLIT_KERNEL (test_stage4_yuv420_output.cpp). The macro is
    # defined for every target by cmake/halide_aot.cmake from the same variable
    # that selects the library's Stage4 archives, so this binary's view of the
    # build configuration is identical to dng_decoder_native's.
    add_dependencies(test_stage4_yuv420_output_android dng_decoder_native)
endif()

# =============================================================================
# DNG_LINUX_TEST_LIBS: the Linux counterpart of the `${COREFOUNDATION_LIBRARY}
# ${CORESERVICES_LIBRARY} ${METAL_LIBRARY} ${FOUNDATION_LIBRARY}` frameworks
# the `if(APPLE)` blocks below append. Those blocks are purely
# platform-runtime linking, so each gets a sibling `if(DNG_LINUX_TEST_LIBS)`
# block appending libdl + pthreads: the Halide runtime archive the test
# targets link directly dlopen's libvulkan.so.1 and spawns worker threads,
# exactly as ffi.cmake's own `elseif(UNIX AND NOT APPLE)` branch does for
# dng_decoder_native. Guard is `UNIX AND NOT APPLE AND NOT ANDROID` (in CMake
# APPLE implies UNIX, and Android also matches UNIX AND NOT APPLE).
# Empty on every other platform, so the sibling blocks are no-ops there.
# =============================================================================
if(UNIX AND NOT APPLE AND NOT ANDROID)
    find_package(Threads REQUIRED)
    set(DNG_LINUX_TEST_LIBS ${CMAKE_DL_LIBS} Threads::Threads)
endif()

# =============================================================================
# Test targets — only built for native host builds (not cross-compile, not
# generator-only). Guarded to prevent Android/cross-compile breakage.
# =============================================================================
if(NOT DNG_CROSS_BUILD)

# P12-W0B-03: production C ABI verification harness.
add_executable(dng_ffi_harness tests/dng_ffi_harness.cpp)
target_include_directories(dng_ffi_harness PRIVATE ${INC_DIR})
target_link_libraries(dng_ffi_harness PRIVATE dng_decoder_native)

# 2026-08-16 CFA phase: end-to-end pixel color-correctness gate. Decodes a
# real DNG through the production C ABI and asserts a known channel relation
# (blue sky must have B >> R), which is the only observable a wrong Bayer
# phase corrupts. Driven by run_decode_matrix.py against an external sample.
add_executable(test_cfa_color tests/test_cfa_color.cpp)
target_include_directories(test_cfa_color PRIVATE ${INC_DIR})
target_link_libraries(test_cfa_color PRIVATE dng_decoder_native)

# H1 colour gate (spec section 7.5): HEIC decode vs an ImageIO reference.
# Guarded on DNG_ENABLE_HEIF because the executable calls the still decode surface
# (ceyx_still_decode_rgba), which needs HEIF ON for a real HEIC decode.
if(DNG_ENABLE_HEIF)
    add_executable(test_heif_color tests/test_heif_color.cpp)
    target_include_directories(test_heif_color PRIVATE ${INC_DIR})
    target_link_libraries(test_heif_color PRIVATE dng_decoder_native)
endif()

# Encode route: RGBA8 -> JPEG/WebP C ABI harness. Links the shipped
# dylib (not the TU) so the gate proves the EXPORTED symbols, which is what the
# Dart FFI lookup resolves.
add_executable(ceyx_encode_harness tests/ceyx_encode_harness.cpp)
target_include_directories(ceyx_encode_harness PRIVATE ${INC_DIR})
target_link_libraries(ceyx_encode_harness PRIVATE dng_decoder_native)

# Plain-C raw pipeline contract ABI test (raw_pipeline_contract.h).
# Pure header test, no LibRaw/decoder dependency.
add_executable(test_raw_contract_abi tests/test_raw_contract_abi.cpp)
target_include_directories(test_raw_contract_abi PRIVATE ${INC_DIR})

# Magic-byte RawFileRouter test. src/pipeline/raw_file_router.cpp is
# already swept into dng_decoder_native by the file(GLOB_RECURSE
# NATIVE_SOURCES ...) above; no LibRaw/DNG SDK/Halide dependency.
add_executable(test_raw_file_router
    tests/test_raw_file_router.cpp
    src/pipeline/raw_file_router.cpp)
target_include_directories(test_raw_file_router PRIVATE ${INC_DIR})

# Layout classification + RawGpuInput validator test.
# src/pipeline/raw_contract_validate.cpp is already swept into dng_decoder_native by
# the GLOB_RECURSE above.
add_executable(test_raw_layout_contract
    tests/test_raw_layout_contract.cpp
    src/pipeline/raw_contract_validate.cpp)
target_include_directories(test_raw_layout_contract PRIVATE ${INC_DIR})

# Pure 8-case EXIF orientation pass. No
# Halide/DNG-SDK/LibRaw dependency (deliberately standalone), so this links directly against the one source file rather than
# the whole decoder library, same pattern as test_raw_layout_contract above.
add_executable(test_ceyx_orient
    tests/test_ceyx_orient.cpp
    tests/oracle/ceyx_orient_oracle.cpp)
target_include_directories(test_ceyx_orient PRIVATE ${INC_DIR})

# Histogram-based auto-exposure estimator, plain math over a
# caller-supplied buffer view -- no LibRaw/Halide/DNG SDK dependency, so this
# links directly against the two sources rather than the whole decoder
# library, same pattern as test_raw_layout_contract above.
add_executable(test_raw_auto_exposure
    tests/test_raw_auto_exposure.cpp
    src/pipeline/raw_auto_exposure.cpp)
target_include_directories(test_raw_auto_exposure PRIVATE ${INC_DIR})

# Shared Stage4 core + LibRaw RenderParams builder test.
# src/pipeline/raw_render_params_builder.cpp is already swept into
# dng_decoder_native by the GLOB_RECURSE above.
add_executable(test_raw_render_params tests/test_raw_render_params.cpp)
target_include_directories(test_raw_render_params PRIVATE ${INC_DIR})
target_link_libraries(test_raw_render_params PRIVATE dng_decoder_native dng_sdk)
if(APPLE)
    target_link_libraries(test_raw_render_params PRIVATE
        ${COREFOUNDATION_LIBRARY} ${CORESERVICES_LIBRARY})
endif()
if(DNG_LINUX_TEST_LIBS)
    target_link_libraries(test_raw_render_params PRIVATE ${DNG_LINUX_TEST_LIBS})
endif()

# Param-cache counter gate. Links the production dylib and is driven locally,
# never in CI.
add_executable(test_render_parameter_cache tests/test_render_parameter_cache.cpp)
target_include_directories(test_render_parameter_cache PRIVATE ${INC_DIR})
target_link_libraries(test_render_parameter_cache PRIVATE dng_decoder_native)

# Per-lane persistent device arena allocation counters.
add_executable(test_persistent_device_arena tests/test_persistent_device_arena.cpp)
target_include_directories(test_persistent_device_arena PRIVATE ${INC_DIR})
target_link_libraries(test_persistent_device_arena PRIVATE dng_decoder_native)

# Arena idle release down to a lane floor. Needs
# ${HALIDE_DIR}/include on top of ${INC_DIR}, unlike its sibling above,
# because S3 constructs a halide_buffer_t of its own to hold a live region
# binding open across a shrink call.
add_executable(test_persistent_device_arena_shrink
    tests/test_persistent_device_arena_shrink.cpp)
target_include_directories(test_persistent_device_arena_shrink PRIVATE
    ${INC_DIR}
    ${HALIDE_DIR}/include)
target_link_libraries(test_persistent_device_arena_shrink PRIVATE dng_decoder_native)

# DNG-route DecodeContext idle decommit, cases D1-D6. Needs ${SRC_DIR}/pipeline for decode_context.h and
# ${HALIDE_DIR}/include for the HalideBuffer.h that header pulls in.
# It constructs its OWN small DecodeSlotPool and never calls decodeSlotPool():
# touching the process-wide accessor would mmap 8 x 1.5 GiB just to run a test.
add_executable(test_dng_slot_decommit tests/test_dng_slot_decommit.cpp)
target_include_directories(test_dng_slot_decommit PRIVATE
    ${INC_DIR}
    ${SRC_DIR}/pipeline
    ${HALIDE_DIR}/include)
target_link_libraries(test_dng_slot_decommit PRIVATE dng_decoder_native)

# The idle funnel's shared telemetry on every
# leg. The first case needs no GPU/file; the rest take one decodable RAW as argv[1].
# The last case calls the adapter's prepare_slot_reuse directly (an internal
# symbol, not exported from the DLL), so the adapter TU is compiled in too.
add_executable(test_idle_funnel tests/test_idle_funnel.cpp src/ffi/heap_page_return.cpp)
target_include_directories(test_idle_funnel PRIVATE
    ${INC_DIR}
    ${SRC_DIR}/ffi
    ${SRC_DIR}/pipeline
    ${HALIDE_DIR}/include)
target_link_libraries(test_idle_funnel PRIVATE dng_decoder_native)
add_dependencies(test_idle_funnel dng_decoder_native)

# Memory-reclamation campaign M5: VirtualRegion contract V1-V5, every leg.
add_executable(test_virtual_region tests/test_virtual_region.cpp)
target_include_directories(test_virtual_region PRIVATE ${SRC_DIR}/pipeline ${CMAKE_CURRENT_SOURCE_DIR}/tests)

# Under-load gate for decodes into GPU-visible pool slots
# (ceyx_pool_aligned_alloc): the driver that catches a missing
# halide_device_sync under concurrency, on success and kernel-failure returns.
add_executable(test_concurrent_raw_decode_wrapped
    tests/test_concurrent_raw_decode_wrapped.cpp)
target_include_directories(test_concurrent_raw_decode_wrapped PRIVATE
    ${INC_DIR})
target_link_libraries(test_concurrent_raw_decode_wrapped PRIVATE dng_decoder_native)

# -----------------------------------------------------------------------------
# The LibRaw/RawSpeed3 wiring below is NOT
# a test dependency — it supplies dng_decoder_native's own usage requirements
# (libraw/ include path, the `raw` static lib) for
# src/pipeline/libraw_frontend.cpp, which is always in NATIVE_SOURCES —
# cross builds included. It was nevertheless sitting inside the host-only
# `if(NOT DNG_CROSS_BUILD)` block, so the Android leg of the bare watchdog run
# compiled libraw_frontend.cpp with no libraw include path
# ("fatal error: 'libraw/libraw.h' file not found").
#
# The block therefore has to run for cross builds too, so the host-only guard
# is closed here and reopened just below, after the wiring. It is deliberately
# NOT moved to third_party.cmake: that fragment is include()d first
# (CMakeLists.txt:61), i.e. BEFORE find_package(Halide) (generators.cmake:36),
# and running RawSpeed3's add_subdirectory() before Halide is configured is the
# documented zlib/`_uncompress` link hazard this block was deferred to avoid
# (see the option() comment at CMakeLists.txt:78-92). Keeping it in place keeps
# the host command order byte-identical; only the cross path gains it.
endif() # NOT DNG_CROSS_BUILD (host test targets, part 1 of 2)

# Re-guard: the `if(NOT DNG_HOST_GENERATORS_ONLY)`
# block opened at the top of this file is closed here and re-opened at the
# top of generic_raw.cmake, because CMake requires flow-control blocks to
# balance within one file. The condition is unchanged in between.
endif() # NOT DNG_HOST_GENERATORS_ONLY (continued in generic_raw.cmake)
