# gate_tools.cmake - verification tools: built with the native build, driven by the
# one run_tests.py opcode-differ case, never referenced by a CI workflow (user
# decisions 2026-11-22). Sources live in native/tools/gate/.
# Same source on every platform: host targets (macOS, Windows, Linux) link the
# pipeline sources statically like test_decode, the Android cross build links the
# shipped .so like test_decode_android (tests_early.cmake).

# Per-sample GPU opcode chain vs Adobe DNG SDK differ (modes: parse, run).
if(ANDROID AND DNG_CROSS_BUILD)
add_executable(dng_opcode_gpu_differ_android tools/gate/dng_opcode_gpu_differ.cpp)
target_include_directories(dng_opcode_gpu_differ_android PRIVATE
    ${INC_DIR}
    ${SRC_DIR}
    ${SRC_DIR}/pipeline
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include)
target_link_libraries(dng_opcode_gpu_differ_android PRIVATE
    dng_decoder_native
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_probe${DNG_AOT_LIB_EXT})
endif()

if(NOT DNG_HOST_GENERATORS_ONLY AND NOT DNG_CROSS_BUILD)
add_executable(dng_opcode_gpu_differ tools/gate/dng_opcode_gpu_differ.cpp
    ${CEYX_PIPELINE_STATIC_SOURCES})
target_include_directories(dng_opcode_gpu_differ PRIVATE
    ${INC_DIR}
    ${SRC_DIR}
    ${SRC_DIR}/pipeline
    ${DNG_SDK_DIR}
    ${HALIDE_OUTPUT_DIR}
    ${HALIDE_DIR}/include)
ceyx_link_pipeline_static(dng_opcode_gpu_differ)
endif()

# Phase 24 sample tool: 8/16-bit DNG or X-Trans RAF -> uint16 / float / uint32 DNG converter
# and SDK render verifier (native/tools/samples/, driven by make_phase24_samples.py).
# Links the SDK and the LibRaw frontend (dng_decoder_native) for the RAF input.
if(NOT DNG_HOST_GENERATORS_ONLY AND NOT DNG_CROSS_BUILD)
add_executable(dng_sample_tool tools/samples/dng_sample_tool.cpp)
target_include_directories(dng_sample_tool PRIVATE ${INC_DIR} ${DNG_SDK_DIR})
target_link_libraries(dng_sample_tool PRIVATE dng_decoder_native libraw_vendored dng_sdk)
add_dependencies(dng_sample_tool dng_decoder_native)
if(APPLE)
    target_link_libraries(dng_sample_tool PRIVATE ${COREFOUNDATION_LIBRARY} ${CORESERVICES_LIBRARY})
endif()
if(DNG_LINUX_TEST_LIBS)
    target_link_libraries(dng_sample_tool PRIVATE ${DNG_LINUX_TEST_LIBS})
endif()
endif()
