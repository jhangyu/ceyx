"""How every CMake test executable in native/cmake/tests*.cmake and gate_tools.cmake is run.

kind = "runner:<file>#<group>" -- run by the unified test runner <file>, in
                                  setup group <group> (setup done once per run)
       "ci-build:<file>"       -- built (never run) by CI; <file> references it
check_test_manifest.py fails when an executable is missing here.
"""

_RUNNER = "runner:native/tests/run_tests.py"
HOST = _RUNNER + "#host"
LIBRARY = _RUNNER + "#library"
GPU_DECODE = _RUNNER + "#gpu-decode"
MEMORY = _RUNNER + "#memory"

GATES: dict[str, str] = {
    # host: no shared state, no GPU decode.
    "test_raw_layout_contract": HOST,
    "test_raw_file_router": HOST,
    "test_raw_auto_exposure": HOST,
    "test_libraw_frontend": HOST,
    # library: links dng_decoder_native, no GPU decode.
    "test_abi_layout": LIBRARY,
    "test_raw_render_params": LIBRARY,
    "test_slot_config": LIBRARY,
    "test_codec_roundtrip": LIBRARY,
    "test_yuv420_to_rgba": LIBRARY,
    "test_codec_heif": LIBRARY,
    "test_heif_color": LIBRARY,
    # gpu-decode: device + samples, serial on one GPU.
    "test_decode": GPU_DECODE,
    "dng_ffi_harness": GPU_DECODE,
    "test_device_handoff": GPU_DECODE,
    "ceyx_kernel_tests": GPU_DECODE,
    "test_vulkan_block_release": GPU_DECODE,
    "ceyx_decode_tests": GPU_DECODE,
    "test_cfa_color": GPU_DECODE,
    "test_stage4_oriented": GPU_DECODE,
    "test_stage4_yuv420_output": GPU_DECODE,
    "test_render_parameter_cache": GPU_DECODE,
    "ceyx_encode_harness": GPU_DECODE,
    "dng_opcode_gpu_differ": GPU_DECODE,
    # memory: the process is the measured object, so one process per case.
    "test_idle_funnel": MEMORY,
    "test_persistent_device_arena": MEMORY,
    "test_persistent_device_arena_shrink": MEMORY,
    "test_concurrent_raw_decode_wrapped": MEMORY,
    "test_concurrent_decode": MEMORY,
    # Built, never run, by CI.
    "orient_capability_probe": "ci-build:native/scripts/ci/orientation.py",
    # Run by hand, outside the test suite.
    "test_decode_android": "manual:native/scripts/android_device_gates.py",
    "dng_ffi_harness_android": "manual:native/scripts/android_device_gates.py",
    "test_device_handoff_android": "manual:native/scripts/android_device_gates.py",
    "ceyx_kernel_tests_android": "manual:native/scripts/android_device_gates.py",
    "test_stage4_oriented_android": "manual:native/scripts/android_device_gates.py",
    "test_stage4_yuv420_output_android": "manual:native/scripts/android_device_gates.py",
    "gpu_gate_device_driver_android": "manual:native/scripts/android_device_gates.py",
    "test_idle_funnel_android": "manual:native/scripts/android_device_gates.py",
    "dng_opcode_gpu_differ_android": "manual:native/tests/run_opcode_gpu_differ.py",
    "test_concurrent_decode_android": "manual:native/scripts/throughput_gate.py",
    "dng_sample_tool": "manual:native/tools/samples/make_phase24_samples.py",
}
