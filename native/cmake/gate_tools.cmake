# gate_tools.cmake - opt-in verification tools: built on demand, never run by CI
# or the test suite (user decision 2026-11-22). Sources live in native/tools/gate/.
# Host builds only, like the test targets.
if(NOT DNG_HOST_GENERATORS_ONLY AND NOT DNG_CROSS_BUILD)

# Per-sample GPU opcode chain vs Adobe DNG SDK differ (modes: parse, run).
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
