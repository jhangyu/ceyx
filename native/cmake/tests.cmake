# tests.cmake - host test executables (part 2)
#
# Part 1 (Android cross tests and the
# first host tests) lives in tests_early.cmake; the production generic-RAW
# wiring that used to sit between the two parts lives in generic_raw.cmake.

# Re-guard (split mechanics): see the end of generic_raw.cmake.
if(NOT DNG_HOST_GENERATORS_ONLY)

# Host-only guard reopened; everything from here on is test-target
# territory again. The `endif()` at the very bottom of this file closes it.
if(NOT DNG_CROSS_BUILD)

    add_executable(test_libraw_frontend
        tests/test_libraw_frontend.cpp
        src/pipeline/libraw_frontend.cpp
        src/pipeline/raw_contract_validate.cpp)
    target_include_directories(test_libraw_frontend PRIVATE ${INC_DIR})
    target_link_libraries(test_libraw_frontend PRIVATE libraw_vendored)

    # Decode-library cases, one process (tests/ceyx_decode_tests.cpp):
    #   test_raw_diagnostics_freshness - decode-into populates this call's RAW
    #                                    diagnostics (runs on its own thread)
    #   test_ceyx_decode_into          - caller-owned-buffer decode: refusals,
    #                                    ownership, failure leaves the buffer alone
    #   test_raw_end_to_end            - generic RAW route end to end, pixel hashes
    #   test_raw_hardening             - malformed input, limits, cancellation,
    #                                    GPU-mandatory
    #   test_raw_sized_decode          - LibRaw scaled decode extent
    #   test_libraw_adapter            - the LibRaw -> RawGpuInput adapter
    # Links the production library on purpose, so the exported C ABI and the
    # SHARED RGBA pool are the ones under test rather than a second copy. The
    # adapter case also calls internals that need the DNG SDK headers/archive.
    add_executable(ceyx_decode_tests
        tests/ceyx_decode_tests.cpp
        tests/test_raw_diagnostics_freshness.cpp
        tests/test_ceyx_decode_into.cpp
        tests/test_raw_end_to_end.cpp
        tests/test_raw_hardening.cpp
        tests/test_raw_sized_decode.cpp
        tests/test_libraw_adapter.cpp)
    target_include_directories(ceyx_decode_tests PRIVATE
        ${INC_DIR}
        ${SRC_DIR}
        ${DNG_SDK_DIR}
        ${HALIDE_OUTPUT_DIR}
        ${HALIDE_DIR}/include)
    target_link_libraries(ceyx_decode_tests dng_decoder_native libraw_vendored dng_sdk)
    add_dependencies(ceyx_decode_tests dng_decoder_native)
    if(APPLE)
        target_link_libraries(ceyx_decode_tests
            ${COREFOUNDATION_LIBRARY} ${CORESERVICES_LIBRARY}
            ${METAL_LIBRARY} ${FOUNDATION_LIBRARY})
    endif()
    if(DNG_LINUX_TEST_LIBS)
        target_link_libraries(ceyx_decode_tests ${DNG_LINUX_TEST_LIBS})
    endif()


# W5-4 / TD-2: Device handoff path independent test.
# Validates that Stage3→Stage4 (lossless) and Stage2→Stage4 (lossy) device
# handoff paths produce bit-identical (PSNR ≥99dB) output vs host-copy fallback.
add_executable(test_device_handoff tests/test_device_handoff.cpp
    ${CEYX_PIPELINE_STATIC_SOURCES})
target_include_directories(test_device_handoff PRIVATE
    ${INC_DIR}
    ${SRC_DIR}
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include)
ceyx_link_pipeline_static(test_device_handoff)

# PRODUCTION fused Stage4 EXIF-orientation gate, every GPU backend: dispatches
# this build's Stage4 kernel family directly (not through the host bridge, so
# device_interface/device can be inspected before copy_to_host()) and uses
# native/tests/oracle/ceyx_orient_oracle.cpp as the CPU oracle (a TEST-ONLY
# oracle, kept out of the shipping library). Links the production library, as
# its Android twin test_stage4_oriented_android (tests_early.cmake) does.
# The exe dispatches Stage4 AOT kernels itself, so it holds its own static
# Halide runtime (the AOT libs and halide_runtime reach it through the
# library's link interface, ffi.cmake). Selection must configure THAT
# runtime: on Windows the library's exported selection configures only the
# DLL's copy. Same two sources as CEYX_KERNEL_TEST_SOURCES.
add_executable(test_stage4_oriented tests/test_stage4_oriented.cpp
    tests/oracle/ceyx_orient_oracle.cpp
    src/pipeline/gpu_capability.cpp
    src/pipeline/vulkan_device_selection.cpp)
target_include_directories(test_stage4_oriented PRIVATE
    ${INC_DIR} ${SRC_DIR} ${DNG_SDK_DIR} ${HALIDE_OUTPUT_DIR} ${HALIDE_DIR}/include)
target_link_libraries(test_stage4_oriented PRIVATE dng_decoder_native)
add_dependencies(test_stage4_oriented dng_decoder_native)

# Concurrent-vs-serial byte-for-byte correctness gate.
# Source set and link list mirror test_device_handoff above — this target also
# compiles the pipeline sources directly, so it needs the identical AOT
# archives and dependency chain (including both DNG_STAGE4_SPLIT_KERNEL
# branches and the platform link libs).
# This target is STATICALLY linked
# and lists its pipeline sources by hand, so — unlike the dylib, where
# pipeline.cmake's GLOB_RECURSE sweeps src/pipeline/*.cpp in automatically — the
# two override TUs must be named here or the binary silently contains
# NEITHER (a colour-identity run driven by a binary with zero queue-pool
# symbols says nothing about the changed code path). dng_metal_context.cpp =
# the per-thread MTLCommandQueue pool; dng_copy_lock.cpp = the striped
# device-copy locks, whose entries return failed Metal command buffers through
# metal_command_buffer_status.cpp (so that TU comes with it).
# All three are Apple-only via their own #if guards; elsewhere they are empty objects.
add_executable(test_concurrent_decode tests/test_concurrent_decode.cpp
    src/pipeline/dng_pipeline.cpp
    src/pipeline/dng_halide_device.cpp
    src/pipeline/gpu_capability.cpp
    src/pipeline/vulkan_device_selection.cpp
    src/pipeline/gpu_segmented_dispatch.cpp
    src/pipeline/dng_metal_context.cpp
    src/pipeline/dng_copy_lock.cpp
    src/pipeline/metal_command_buffer_status.cpp
    src/pipeline/dng_opcodelist2_halide.cpp
    src/pipeline/dng_mosaic_halide.cpp
    src/pipeline/dng_warp_halide.cpp
    src/pipeline/dng_warp_position_bound.cpp
    src/pipeline/dng_warp_sdk_geometry.cpp
    src/pipeline/dng_opcode_gpu.cpp
    src/pipeline/dng_opcode_gpu_lut.cpp
    src/pipeline/dng_opcode_gpu_rowcol.cpp
    src/pipeline/dng_opcode_gpu_gainmap.cpp
    src/pipeline/dng_opcode_gpu_vignette.cpp
    src/pipeline/dng_opcode_gpu_trim.cpp
    src/pipeline/dng_opcode_gpu_badpixels_constant.cpp
    src/pipeline/dng_opcode_gpu_badpixels_list.cpp
    src/pipeline/dng_opcode_gpu_warp.cpp
    src/pipeline/dng_opcode_gpu_pixel_range.cpp
    src/pipeline/dng_linearize_gpu.cpp
    src/pipeline/dng_render_halide.cpp
    src/pipeline/render_parameter_upload_cache.cpp
    src/pipeline/raw_persistent_device_arena.cpp
    src/pipeline/gpu_host_memory.cpp
    src/pipeline/gpu_transfer_counters.cpp)
target_include_directories(test_concurrent_decode PRIVATE
    ${INC_DIR}
    ${SRC_DIR}
    ${SRC_DIR}/pipeline
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include)
ceyx_link_pipeline_static(test_concurrent_decode)

# R4 item 1: slot-configuration bookkeeping.
#
# Links the real dng_decoder_native dylib rather than recompiling the pipeline
# sources: recompiling dng_pipeline.cpp would drag the whole Halide AOT chain
# in for a bookkeeping test, and linking the dylib means the C ABI groups
# exercise the symbol AS EXPORTED FROM THE SHIPPING ARTIFACT. That is the
# lesson recorded at the test_concurrent_decode block above (a test binary
# missing the campaign's TUs silently contains none of the changed code).
#
# DecodeSlotPool is header-only (src/pipeline/decode_context.h) and needs only
# HalideBuffer.h plus the C++ stdlib — verified, no DNG SDK dependency — so the
# local-pool groups compile without any of the heavy include dirs.
# (Block authored by impl-sync-opus; applied by lead-r1-opus, tests.cmake being
# a lead-serialised shared file this round.)
add_executable(test_slot_config tests/test_slot_config.cpp)
target_include_directories(test_slot_config PRIVATE
    ${INC_DIR}
    ${SRC_DIR}/pipeline
    ${HALIDE_DIR}/include)
target_link_libraries(test_slot_config dng_decoder_native)

# Generic-RAW link closure for the dual-route.
# The harness above compiles the DNG pipeline sources directly and does NOT link
# dng_decoder_native, so reaching raw_pipeline_decode_file requires the generic
# RAW sources here too. Without this, every non-DNG input fails -2
# (kDngErrParseFailed) because dng_pipeline.cpp never calls the RAW router —
# which made ARW, the workload that motivated the campaign, unmeasurable.
# Scoped strictly to this target; DNG behaviour is unchanged (the DNG branch of
# decodeRouted is the identical call it always made).
    target_sources(test_concurrent_decode PRIVATE
        src/pipeline/raw_file_router.cpp
        src/pipeline/raw_gpu_pipeline.cpp
        # raw_gpu_pipeline.cpp's decode_file_*_into entries call
        # raw_timing_log_emit (src/pipeline/raw_timing_log.cpp). The shipped
        # dylib picks that TU up from pipeline.cmake's src/ glob; this target
        # compiles the pipeline sources directly, so it must name the TU or the
        # link fails on an undefined raw_timing_log_emit.
        src/pipeline/raw_timing_log.cpp
        src/pipeline/raw_contract_validate.cpp
        src/pipeline/raw_auto_exposure.cpp
        src/pipeline/raw_render_eval.cpp
        src/pipeline/raw_render_params_builder.cpp
        src/pipeline/libraw_frontend.cpp
        src/pipeline/libraw_gpu_input_adapter.cpp
        # raw_gpu_pipeline.cpp's decodeFileImpl delegates DNG-probed inputs back
        # to the DNG FFI through ceyx_decode_into_buffer
        # (ceyx_decode_into_ffi.cpp). The harness never reaches that
        # delegation — it routes DNG itself, before calling the RAW path —
        # but the symbol must resolve.
        # ceyx_decode_into_ffi.cpp itself calls raw_record_decode_into_diagnostics
        # (raw_ffi_api.cpp:109 / raw_ffi_api.h:104), so that file joins the link
        # too.
        src/ffi/dng_ffi_api.cpp
        src/ffi/heap_page_return.cpp
        src/ffi/ceyx_decode_into_ffi.cpp
        # The decode-into body lives in the pipeline layer.
        src/pipeline/decode_into.cpp
        src/pipeline/device_memory_admission.cpp
        src/ffi/raw_ffi_api.cpp)
    target_link_libraries(test_concurrent_decode
        libraw_vendored
        ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT}
        ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT}
        ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT})
    add_dependencies(test_concurrent_decode
        raw_bayer_demosaic_aot_target
        raw_xtrans_demosaic_aot_target
        raw_linear_rgb_normalize_aot_target)

# Sized decode acceptance gate (extent / crop-vs-scale / memory).
# Drives the PRODUCTION sized entry (dng_pipeline_decode_to_rgb_sized) and
# compares against a same-ordering CPU reference rendered through the production
# Stage4 AOT. Like other tests that reach production render-param construction,
# it #includes dng_render_halide.cpp directly to reach buildRenderParams, so
# that file must NOT be listed as a separate source here or every symbol in it
# would be defined twice.
add_executable(test_sized_decode tests/test_sized_decode.cpp
    src/pipeline/dng_pipeline.cpp
    src/pipeline/dng_halide_device.cpp
    src/pipeline/gpu_capability.cpp
    src/pipeline/vulkan_device_selection.cpp
    src/pipeline/gpu_segmented_dispatch.cpp
    src/pipeline/dng_opcodelist2_halide.cpp
    src/pipeline/dng_mosaic_halide.cpp
    src/pipeline/dng_warp_halide.cpp
    src/pipeline/dng_warp_position_bound.cpp
    src/pipeline/dng_warp_sdk_geometry.cpp
    src/pipeline/dng_opcode_gpu.cpp
    src/pipeline/dng_opcode_gpu_lut.cpp
    src/pipeline/dng_opcode_gpu_rowcol.cpp
    src/pipeline/dng_opcode_gpu_gainmap.cpp
    src/pipeline/dng_opcode_gpu_vignette.cpp
    src/pipeline/dng_opcode_gpu_trim.cpp
    src/pipeline/dng_opcode_gpu_badpixels_constant.cpp
    src/pipeline/dng_opcode_gpu_badpixels_list.cpp
    src/pipeline/dng_opcode_gpu_warp.cpp
    src/pipeline/dng_opcode_gpu_pixel_range.cpp
    src/pipeline/dng_linearize_gpu.cpp
    src/pipeline/render_parameter_upload_cache.cpp
    src/pipeline/raw_persistent_device_arena.cpp
    src/pipeline/dng_metal_context.cpp
    src/pipeline/gpu_host_memory.cpp
    src/pipeline/gpu_transfer_counters.cpp)
target_include_directories(test_sized_decode PRIVATE
    ${INC_DIR}
    ${SRC_DIR}
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include)
target_link_libraries(test_sized_decode
    dng_sdk
    Halide::Halide
    # The shipping library's pipeline AOT list (halide_aot.cmake), so a new
    # kernel family is linked here without editing this file.
    ${DNG_PIPELINE_AOT_LIBS})
if(DNG_USE_LIBJPEG)
    target_link_libraries(test_sized_decode ${JPEG_LIBRARIES})
endif()
add_dependencies(test_sized_decode ${DNG_PIPELINE_AOT_TARGETS})
# See the test_device_handoff block above.
target_link_libraries(test_sized_decode
    ${DNG_FUSED_BAYER_AOT_LIBS})
if(TARGET raw_bayer_fused_render_aot_target)
    add_dependencies(test_sized_decode ${DNG_FUSED_BAYER_AOT_TARGETS})
endif()
# tests/test_sized_decode.cpp #includes dng_render_halide.cpp (see the
# add_executable note above), so the Stage-4 family of the build is required here too.
if(DNG_STAGE4_SPLIT_KERNEL)
    target_link_libraries(test_sized_decode ${DNG_STAGE4_SPLIT_AOT_LIBS})
    add_dependencies(test_sized_decode ${DNG_STAGE4_SPLIT_AOT_TARGETS})
else()
    target_link_libraries(test_sized_decode ${DNG_STAGE4_NONSPLIT_AOT_LIBS})
    add_dependencies(test_sized_decode ${DNG_STAGE4_NONSPLIT_AOT_TARGETS})
endif()
if(APPLE)
    target_link_libraries(test_sized_decode ${COREFOUNDATION_LIBRARY} ${CORESERVICES_LIBRARY} ${METAL_LIBRARY} ${FOUNDATION_LIBRARY})
endif()
if(DNG_LINUX_TEST_LIBS)
    target_link_libraries(test_sized_decode ${DNG_LINUX_TEST_LIBS})
endif()

# DNG SDK Decode Pipeline Test Tool (with Halide Stage3 demosaic)
add_executable(test_decode tests/test_decode.cpp
    ${CEYX_PIPELINE_STATIC_SOURCES})
target_include_directories(test_decode PRIVATE
    ${INC_DIR}
    ${SRC_DIR}
    ${SRC_DIR}/pipeline
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include)
ceyx_link_pipeline_static(test_decode)

# Synthetic GPU kernel checks, one process (tests/ceyx_kernel_tests.cpp):
#   test_cfa_phase             - bilinear demosaic AOT kernel + CFA phase
#                                resolver on all four Bayer phases
#   test_raw_bayer_kernel      - fused normalize + Bayer demosaic AOT kernel vs
#                                same-algorithm CPU reference + phase oracle
#   test_raw_xtrans_kernel     - fused normalize + X-Trans 6x6 demosaic vs CPU
#                                reference, 5x5 coverage, constant-field oracle
#   test_raw_linear_rgb_kernel - linear-RGB normalize vs CPU reference,
#                                constant-field oracle, strided source
# No sample files. raw_demosaic_reference.cpp calls all three raw AOT kernels,
# so all three archives are linked.
add_executable(ceyx_kernel_tests ${CEYX_KERNEL_TEST_SOURCES})
target_include_directories(ceyx_kernel_tests PRIVATE
    ${INC_DIR}
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include)
# dng_sdk: the resolver case feeds dng_resolve_cfa_phase a synthetic dng_mosaic_info.
target_link_libraries(ceyx_kernel_tests
    dng_sdk
    Halide::Halide
    halide_runtime
    ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT})
add_dependencies(ceyx_kernel_tests
    halide_runtime_target
    dng_demosaic_aot_target
    raw_bayer_demosaic_aot_target
    raw_xtrans_demosaic_aot_target
    raw_linear_rgb_normalize_aot_target)
if(APPLE)
    target_link_libraries(ceyx_kernel_tests ${COREFOUNDATION_LIBRARY} ${CORESERVICES_LIBRARY} ${METAL_LIBRARY} ${FOUNDATION_LIBRARY})
endif()
if(DNG_LINUX_TEST_LIBS)
    target_link_libraries(ceyx_kernel_tests ${DNG_LINUX_TEST_LIBS})
endif()

# --- Codec expansion (2026-08-30) ------------------------------------------
# test_abi_layout has no external codec dependency: it only pins struct layouts
# and error-code values, so it builds even on a platform with no dist at all.
add_executable(test_abi_layout tests/test_abi_layout.cpp)
target_include_directories(test_abi_layout PRIVATE ${INC_DIR})
target_link_libraries(test_abi_layout PRIVATE dng_decoder_native)

# Codec round-trip targets (2026-08-30 codec expansion, Tasks 7/8/9).
add_executable(test_codec_roundtrip tests/test_codec_roundtrip.cpp)
target_include_directories(test_codec_roundtrip PRIVATE ${INC_DIR} ${SRC_DIR})
target_link_libraries(test_codec_roundtrip PRIVATE dng_decoder_native)

add_executable(test_codec_heif tests/test_codec_heif.cpp)
target_include_directories(test_codec_heif PRIVATE ${INC_DIR} ${SRC_DIR})
target_link_libraries(test_codec_heif PRIVATE dng_decoder_native)

# --- the yuv420 output arm's correctness suite -----
# Linked against the SHARED library on purpose:
# compiling the pipeline sources into a test links
# none of the shipping code, so a green from that shape says nothing about the
# artifact -- and "the yuv420 symbol is not in the shipped binary" is exactly
# the silently-absent-feature failure this campaign has already paid for.
#
# The ceyx_* entries are always compiled, and the cases report their own
# failures rather than failing to build.
#
# It reaches libjpeg through the dylib's own encode/still surface
# (ceyx_encode_rgba8 / ceyx_still_decode_rgba), which is Y4a's INDEPENDENT
# authority -- asserting the converter against the oracle it was transcribed
# from cannot fail, so the comparison has to run real libjpeg.
add_executable(test_stage4_yuv420_output tests/test_stage4_yuv420_output.cpp)
target_include_directories(test_stage4_yuv420_output PRIVATE
    ${INC_DIR}
    ${SRC_DIR}
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include
    ${JPEG_INCLUDE_DIRS})
target_link_libraries(test_stage4_yuv420_output dng_decoder_native
                      ${JPEG_LIBRARIES})
add_dependencies(test_stage4_yuv420_output dng_decoder_native)
# --- end yuv420 output arm suite --------------------------------------------

# --- the yuv420 -> RGBA8 CONVERTER's own suite -------
# Distinct target from test_stage4_yuv420_output on purpose: that one owns the
# OUTPUT ARM (do the kernels write the right planes), this one owns the
# CONVERTER alone (given planes, is the inverse libjpeg's, at every extent,
# opaque, allocating nothing). Same shared-dylib linkage rationale as above --
# linking the pipeline sources in would test none of the shipped binary.
#
# No libjpeg include/link: the suite's forward transform is deliberately an
# INDEPENDENT transcription of the vendored sources (so it can fail), and its
# real-output arm goes through the dylib's decode entries.
add_executable(test_yuv420_to_rgba tests/test_yuv420_to_rgba.cpp)
target_include_directories(test_yuv420_to_rgba PRIVATE ${INC_DIR} ${SRC_DIR})
target_link_libraries(test_yuv420_to_rgba dng_decoder_native)
add_dependencies(test_yuv420_to_rgba dng_decoder_native)
# --- end yuv420 converter suite ---------------------------------------------

# --- CI capability probe (orientation fusion) ---------------------
# Deliberately NOT linked against dng_decoder_native: it dlopen's (LoadLibrary
# on Windows) a library PATH given on argv at runtime instead, so the same
# binary can probe either the just-built dylib or, locally, a fixture from an
# older commit (negative control) -- linking it directly would defeat that.
# CMAKE_DL_LIBS is libdl on Linux and empty on macOS/Windows; that variable
# is already collected into DNG_LINUX_TEST_LIBS above for the `if(UNIX AND
# NOT APPLE AND NOT ANDROID)` case, but this target sits outside that block
# so it links CMAKE_DL_LIBS explicitly here instead.
add_executable(orient_capability_probe tests/orient_capability_probe.cpp)
if(UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(orient_capability_probe PRIVATE ${CMAKE_DL_LIBS})
endif()
# The probe's second Stage4 kernel check must
# match whichever second kernel THIS platform actually built and linked into
# dng_decoder_native (ffi.cmake links dng_render_stage4_scaled_preavg when
# DNG_STAGE4_SPLIT_KERNEL is OFF, dng_render_stage4_split when it is ON --
# never both). Deriving ORIENT_PROBE_SPLIT_KERNEL from that SAME variable
# (set earlier in native/cmake/halide_aot.cmake) keeps the probe's kernel
# list in lockstep with the link wiring by construction, instead of a
# second hand-maintained platform check that could silently drift.
if(DNG_STAGE4_SPLIT_KERNEL)
    target_compile_definitions(orient_capability_probe PRIVATE ORIENT_PROBE_SPLIT_KERNEL=1)
endif()
# --- end CI capability probe ---

endif() # NOT DNG_CROSS_BUILD (test targets)

# --- Android device gate binaries (driven by scripts/android_device_gates.py) ---
# Links the shipped dng_decoder_native .so, so the device runs the same
# library code the app ships.
if(ANDROID AND DNG_CROSS_BUILD)
    # idle-memory and transfer-bytes child (run_gpu_gates.py judging).
    add_executable(gpu_gate_device_driver_android tests/gpu_gate_device_driver.cpp)
    target_include_directories(gpu_gate_device_driver_android PRIVATE ${INC_DIR})
    target_link_libraries(gpu_gate_device_driver_android PRIVATE dng_decoder_native)
    add_dependencies(gpu_gate_device_driver_android dng_decoder_native)

    # Driver of the hand-run throughput gate (scripts/throughput_gate.py),
    # not part of the test suite.
    add_executable(test_concurrent_decode_android tests/test_concurrent_decode.cpp)
    target_include_directories(test_concurrent_decode_android PRIVATE
        ${INC_DIR}
        ${SRC_DIR}
        ${SRC_DIR}/pipeline
        ${DNG_SDK_DIR}
        ${HALIDE_OUTPUT_DIR}
        ${HALIDE_DIR}/include)
    target_link_libraries(test_concurrent_decode_android PRIVATE dng_decoder_native)
    add_dependencies(test_concurrent_decode_android dng_decoder_native)
endif()
# --- end Android device gate binaries ---

endif() # NOT DNG_HOST_GENERATORS_ONLY (entire runtime section)
