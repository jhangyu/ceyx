# perf_tools.cmake - performance tools: built on demand, never run by the test
# suite (user ruling R15 2026-10-24, TEST_SUITE_90S_CONTRACT.md). Sources live in
# native/tools/perf/. Host builds only, like the test targets.
if(NOT DNG_HOST_GENERATORS_ONLY AND NOT DNG_CROSS_BUILD)

# Idle funnel G2 (slot refault cost) and G4 (funnel call duration). Calls the
# adapter's prepare_slot_reuse directly (an internal symbol, not exported from
# the DLL), so the adapter TU is compiled in, as for test_idle_funnel.
add_executable(idle_funnel_perf tools/perf/idle_funnel_perf.cpp src/ffi/heap_page_return.cpp)
target_include_directories(idle_funnel_perf PRIVATE
    ${INC_DIR}
    ${SRC_DIR}/ffi
    ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(idle_funnel_perf PRIVATE dng_decoder_native)
add_dependencies(idle_funnel_perf dng_decoder_native)

endif()
