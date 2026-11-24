"""Platform-parity registry (PARITY.md). DATA ONLY; read by check_platform_parity.py.

Every tracked in-scope file containing a platform conditional is listed here.
role:
  adapter      same observable contract on every platform, OS API bound per platform
  accelerator  optional speed-up on a subset of platforms; output-identical and holds
               nothing past the call (PARITY.md clause 3)
  parked       a platform divergence outside the memory-reclamation campaign; reported
               to the user at campaign close, not fixed here
  fork-host    file still hosts a campaign fork listed in open_forks
open_forks: campaign fork ids (plan section 4). A milestone deletes ONLY its own ids,
in the same commit that removes the fork. Campaign end state: no open_forks anywhere.
"""

REQUIRE_CLOSED = False

REGISTRY: dict[str, dict] = {
    "native/include/ceyx_ffi_export.h": {
        "guard_lines": 1, "role": "adapter",
        "contract": "symbol export decoration (dllexport vs visibility default)"},
    "native/include/ceyx_utf8_path.h": {
        "guard_lines": 2, "role": "adapter",
        "contract": "open a UTF-8 path (wide-char API on Windows)"},
    "native/include/dng_pipeline_config.h": {
        "guard_lines": 4, "role": "adapter",
        "contract": "physicalMemoryBytes: the single physical-RAM query (audit A7)"},
    "native/src/ffi/heap_page_return.cpp": {
        "guard_lines": 11, "role": "adapter",
        "contract": "funnel step 3: allocator page return; step 4 cold-page handoff (debug skip toggle read through process_environment_variable); ran/unavailable/refused telemetry (TC-1455)"},
    "native/include/process_environment.h": {
        "guard_lines": 2, "role": "adapter",
        "contract": "process_environment_variable: the one library-side read of the current process environment (Windows GetEnvironmentVariableA, because the /MT DLL has its own CRT environment copy; getenv elsewhere); same value and same not-set meaning on every platform"},
    "native/src/pipeline/gpu_host_memory.cpp": {
        "guard_lines": 5, "role": "adapter",
        "contract": "GPU-visible pool slot memory: Metal no-copy shared buffer over mmap pages / Vulkan HOST_VISIBLE mapped VkBuffer through the arena allocation helper, plus the plain aligned host allocator (Windows _aligned_malloc / POSIX posix_memalign); one registry, find and bind path for every backend"},
    "native/src/display/display_surface_metal.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "display surface backend: IOSurface CVPixelBuffer + Metal texture behind the one ceyx_display_surface C ABI"},
    "native/src/display/display_surface_vulkan.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "display surface backend shared by every Vulkan platform behind the one ceyx_display_surface C ABI"},
    "native/src/display/display_surface_vulkan.h": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Vulkan display surface backend interface (non-Apple builds)"},
    "native/src/display/display_surface_vulkan_android.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Vulkan display surface OS export: AHardwareBuffer import for the engine texture"},
    "native/src/display/display_surface_vulkan_linux.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Vulkan display surface OS export: OPAQUE_FD memory for the engine GL import"},
    "native/src/display/display_surface_vulkan_windows.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Vulkan display surface OS export: D3D11 shared NT handle for the engine texture"},
    "native/src/pipeline/dng_copy_lock.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Metal concurrency correctness (A9); no memory retention"},
    "native/src/pipeline/dng_halide_device.cpp": {
        "guard_lines": 13, "role": "adapter",
        "contract": "Halide device interface binding, device-exists check (Metal device handle / Vulkan context), idle device-memory release (parameter cache on every backend, then the Vulkan pool release; identical DngDeviceReleaseResult semantics), GPU device selection entry (Metal adapter dng_metal_context.cpp, Vulkan adapter vulkan_device_selection.cpp feed one shared selector and fill one GPU capability record, gpu_capability.h), and live device-memory usage and budget (Metal currentAllocatedSize / Vulkan VK_EXT_memory_budget heapUsage) behind one backend-neutral query"},
    "native/src/pipeline/dng_metal_api_gate.h": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Metal API serialisation gate (A9)"},
    "native/src/pipeline/dng_metal_context.cpp": {
        "guard_lines": 3, "role": "adapter",
        "contract": "Metal queue pool / device context (A9); Metal adapter of the GPU capability record"},
    "native/src/pipeline/libraw_frontend.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "LibRaw open on Windows wide path"},
    "native/src/pipeline/metal_command_buffer_status.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Metal adapter of GPU failure reporting: a failed command buffer is returned (halide_error + device_run_failed) by the thread's next GPU wait, as the Vulkan runtime returns it from the run itself"},
    "native/src/pipeline/raw_gpu_timing_probe.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "GPU timing probe backend binding"},
    "native/src/pipeline/raw_persistent_device_arena.cpp": {
        "guard_lines": 4, "role": "adapter",
        "contract": "device allocation of the per-lane arena, parameter cache and Vulkan pool slots (Metal newBufferWithLength Shared/Private, Vulkan vkCreateBuffer+vkAllocateMemory HOST_VISIBLE/DEVICE_LOCAL) and lane thread identity (pthread_self vs GetCurrentThreadId); released by funnel step 1"},
    "native/src/pipeline/vulkan_engine_adapter.h": {
        "guard_lines": 2, "role": "adapter",
        "contract": "OS source of the display engine's GPU adapter LUID (Windows: ceyx_plugin.dll export; elsewhere no engine adapter is published) behind one shared selection call; the selector filters candidates by it identically on every platform"},
    "native/src/pipeline/vulkan_device_selection.cpp": {
        "guard_lines": 1, "role": "adapter",
        "contract": "Vulkan enumeration adapter of the one shared GPU device selector and capability record (Metal adapter: dng_metal_context.cpp), run before the runtime's first context in every image (fork note 12), plus the Vulkan VK_EXT_memory_budget usage reading"},
    "native/src/pipeline/vulkan_device_selection.h": {
        "guard_lines": 1, "role": "adapter",
        "contract": "interface of vulkan_device_selection.cpp (Vulkan builds)"},
    "plugin/lib/src/dng_bindings.dart": {
        "guard_lines": 10, "role": "adapter",
        "contract": "native library file name and loader path per OS"},
    "plugin/lib/src/gpu_shutdown.dart": {
        "guard_lines": 1, "role": "adapter",
        "contract": "exit-hook source chosen by dart:ui availability (Flutter vs headless), not by OS; identical behaviour on every OS (6c91791, user T-G exemption; PARITY.md item 10)"},
}
