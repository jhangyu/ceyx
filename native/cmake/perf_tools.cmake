# perf_tools.cmake - performance tools: built on demand, never run by the test
# suite (user ruling R15 2026-10-24, TEST_SUITE_90S_CONTRACT.md). Sources live in
# native/tools/perf/. Host builds only, like the test targets.
if(NOT DNG_HOST_GENERATORS_ONLY AND NOT DNG_CROSS_BUILD)

# Idle funnel G4 (funnel call duration).
add_executable(idle_funnel_perf tools/perf/idle_funnel_perf.cpp)
target_include_directories(idle_funnel_perf PRIVATE
    ${INC_DIR}
    ${SRC_DIR}/ffi
    ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(idle_funnel_perf PRIVATE dng_decoder_native)
add_dependencies(idle_funnel_perf dng_decoder_native)

endif()
