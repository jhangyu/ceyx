# INVARIANTS

User rulings that affect program behavior (transcribed from the Task 6 remediation contract).

## Rulings 2026-10-04 (memreclaim Task 6)

- R1: G5 Linux/Android limit = option (a): per-platform limit set from real measured numbers (Android device number after the F10 fix is the primary input). Numbers come back to the user before any limit is written.
- R2: Adopt the G5 precondition: step 5 must have lowered resident memory by >= 0.9 x 256 MiB, else G5 = "not observable" FAIL. Windows must be rerun after this change.
- R3: OrbStack docker is an accepted vehicle for the one-time Linux run.
- R4: Fix the ceyx_debug_idle_funnel_counters 7-vs-10 pointer mismatch in both callers (lib/perf/perf_driver.dart, tools/memgate/memgate.py).
- R5: Android F9: if the pre-registered shape sweep finds no qualifying shape, Android gets a recorded exception in the Windows form (re-proven each run).

## Rulings 2026-10-04 (later, memreclaim Task 6)

- G5 limit: ONE unified limit of 6.0x for every platform where step 5 runs (supersedes Windows 5.0); macOS stays N/A (step 5 unavailable). The resident-drop precondition (R2) stays.
- Android F9: recorded exception, same form as Windows. The allocator self-returns at free(); F9 asserts "not observable" and re-proves the basis every run. Basis artifact: docs/logs/2026-10-04/memreclaim-android-adb-fix.txt (sweep: freed-retained 3-12 MiB across 16/64 KiB shapes).
- Halide error handler: the approved design (docs/logs/2026-10-04/halide-error-handler-recommendation.md) proved unsafe on Vulkan: generated pipelines ignore failed GPU copies and segfault after a returning handler (evidence: docs/logs/2026-10-04/vulkan-segv-diagnosis.md). User ruled 2026-10-04: revert and park. Remediation options (ceyx pre-upload with rc checks / forked-runtime null guard + failure flag) are recorded in the diagnosis file for a future campaign.
- G5 criterion = absolute re-access <= 600 ms (user ruling 2026-10-04, supersedes 180 ms of the same day); with this value all three step-5 platforms' measured numbers (Linux ~164 ms, Windows 273 ms, Android 422 ms) are within the gate.
- Windows G4 limit = 150 ms (user ruling 2026-10-04, supersedes 60 ms; basis: 60 ms was never proven on Windows — the morning green ran at limit 100 in a console session measuring 61.7 ms, while ssh-session runs measure 121-137 ms on both v0.1.33 and the fix commits; environment sensitivity recorded, no regression from this campaign).

## Rulings 2026-10-23 (tech-debt cleanup)

- DNG_FORCE_VULKAN retired (user ruling 2026-10-23: the MoltenVK arbitration investigation is concluded). The build option, its compile definition and every DNG_FORCE_VULKAN condition in native sources, CMake and native/scripts/ci/check_platform_parity.py are deleted. Behavior unchanged: Apple builds use the Metal path; Android/Windows/Linux use the Vulkan path. Verification: macOS build + run_decode_matrix.py green; check_platform_parity.py green.
- DNG_DEMOSAIC_WARP_STRICT_FLOAT, DNG_DEMOSAIC_WARP_FAST_CODEGEN and the fast_codegen generator parameter (DngDemosaicWarpGenerator, RectilinearWarpGenerator) retired (user ruling 2026-10-23: the strict_float probe is concluded). Only the former default schedule remains; AOT output is byte-identical (SHA-256 of dng_demosaic_warp.a and rectilinear_warp.a for the macOS Metal and Android Vulkan targets equal before and after). Stage-4 strict_float is unaffected.
- Duplicate HEIF public API merged into the generic still-image API (user ruling 2026-10-23). The Dart Heif* surface and its tests, and the C exports heif_probe, heif_decode_rgba, heif_release, heif_error_name, the HeifResult struct, native/include/heif_api.h and native/src/ffi/heif_ffi_api.cpp are deleted; HEIC/AVIF decode only through ceyx_still_probe / ceyx_still_decode_rgba / ceyx_still_release (CeyxStill* in Dart). The redundant dng_decoder_save_pipeline_cache export is deleted too (warmup already saves the pipeline cache). Halcyon call sites moved to the still API in the same campaign. Verification: nm on the built library shows none of the deleted symbols; test_heif_color and test_codec_heif pass through the still API; run_decode_matrix.py green.
- Every native symbol lookup in the Dart bindings is mandatory (orchestrator decision under the 2026-10-23 cleanup contract: the plugin is unreleased and Halcyon consumes it by path). A library missing any looked-up symbol fails when the bindings are constructed; there is no per-feature availability fallback. A library that cannot be loaded at all ends as CeyxPoolUnavailableException, which Halcyon handles as a logged permanent miss; Halcyon's startup yuv420 capability check is deleted. The raw_* and ceyx_yuv420_to_rgba8 exports are always present because LibRaw is always built in (see the DNG_ENABLE_GENERIC_RAW entry below). Verification: gen_export_manifest.py --check and assert_exports.py green on the built library.
- DNG_ENABLE_GENERIC_RAW retired (user ruling 2026-10-23, contract "User rulings" Q4). LibRaw and RawSpeed3 are always built into dng_decoder_native on every platform (macOS, Android, Windows, Linux); the build option, its compile definition and every condition on it in native sources, CMake, CI workflow comments and docs are deleted. Behavior unchanged: the former default (ON) build is the only build; the exported symbol set is identical and the "RAW" build capability reports 1. Verification: nm export list of the built library equals the pre-change list; run_decode_matrix.py green; git grep GENERIC_RAW finds no hit outside native/third_party and INVARIANTS.md.

## Rulings 2026-10-23 (discrete-GPU campaign)

- Two code paths chosen by measured hardware capability are hardware adaptation, not a platform divergence, and are allowed (user ruling 2026-10-23: "Two arms selected by measured hardware capability = hardware adaptation, NOT a platform divergence. Allowed."). Selection keys on target capability, never on platform name.
- On machines with an integrated and a discrete GPU the default device is the integrated GPU, and a user-facing device option exists (user ruling 2026-10-23: "Default to the integrated GPU; add a user-facing device option.").
- Decodes queue for free VRAM; the effective (VRAM-limited) parallelism is exposed to the caller next to the user's own setting. The user's setting itself stays unclamped (user ruling 2026-10-23, D3).
- A larger Halide Vulkan fork is accepted and is built on every Vulkan platform (user ruling 2026-10-23, D4).
- The display (Flutter texture) path is built on every platform; Android minSdk is 29; the Linux path is validated in an OrbStack docker container and the containers are removed after each experiment (user ruling 2026-10-23, D6, "Option B").
- Host delivery: native code allocates GPU-visible host memory for the Dart pool slots. VK_EXT_external_memory_host is not required, because Android lacks it (user ruling 2026-10-23, host delivery direction).
- DNG routes with an empty OpcodeList3, and warp routes with GPU work, run fully on the device. The Stage 4 hand-off fallback, the lossy Stage 2 failure scatter and the host-source Stage 4 runner are deleted; their failures become decode errors. CPU-only opcodes keep their inherent host step. Precondition: the full sample corpus decodes 100% before the deletion (user ruling 2026-10-23, D7, "Option A").
- Halcyon's full-resolution viewer also uses the native GPU display surface; `decodeImageFromPixels` stays only on thumbnail paths in both repositories (user ruling 2026-10-23, D9).
- yuv420 output planes are written in place at the slot offsets on every backend, through the byte-offset buffer wrap in the Halide Vulkan fork; the three plane read-backs are removed (user ruling 2026-10-23, D20).
- The Vulkan host for gate acceptance is the attached Android phone (serial 10AFCF269C007FB, Mali). Library-level Vulkan gates run on it in the default (unified) and forced-discrete modes. No software-device override is added (user ruling 2026-10-23, D8).

## Rulings 2026-10-24 (discrete-GPU campaign)

- Stage 4 keeps the exact per-pixel HSV colour path, read-optimised (one vector store per pixel, 64-bit packed curve pairs and HSV nodes), with one table layout on every backend. The 3-D colour table is not used. The 75 dB / byte-exact floor stays (user ruling 2026-10-24, D24, "Precision first").
- Packed colour table bytes are identical on every backend. The single read helper in `stage4_packed_colour_table_layout.h` reads each word as two 32-bit floats when the target lacks 64-bit integers (Metal in Halide v21) and as one 64-bit word otherwise. The choice is by target capability, not platform name (user ruling 2026-10-24, D25, "option A").
- The phone yuv420 Cr off-by-one (wrong only after fused Bayer and fused X-Trans decodes in the same process) is a real defect that must be fixed in production code, with one path on every backend (user ruling 2026-10-24, D26, and "請把以上問題全部解決" of the same evening).
- CI only compiles and packages. The spirv-val guard does not go into CI (user ruling 2026-10-24: "不能, claude.md 寫的非常的清楚，ci一律只做編譯").
- The phone throughput gate (Vulkan 2-lane at least 1.2 times 1-lane) gets no long-run allowance. Its run time must be root-caused and reduced to at most 150 s with an honest measurement (user ruling 2026-10-24: "請一路解決到能夠把測試壓進150s為止"; supersedes D22 and D27 of the earlier days).
- The machine with a Windows and NVIDIA discrete GPU is tested last, after every other item is finished (user ruling 2026-10-24: "最後才能測試有nvidia顯卡的電腦").

## Rulings 2026-10-24 (single test entry)

- `python3 native/tests/run_tests.py` is the only test entry. With default arguments it finishes within 90 s (the budget reason, full-resolution real RAW decode on the GPU, is declared in the project CLAUDE.md). It exits non-zero when the total or any single case exceeds its limit (listing the slowest cases), fails on fixed-delay wait words in the test directories, and prints the skip count. No flag, environment switch or default skips tests to meet the budget; deleted tests are deleted, not skipped (user rulings 2026-10-24: R2, R3 and acceptance A3 of the test-suite contract).
- Two fixed waits are recorded exceptions: the 50 ms wait in the concurrent wrapped decode case, and the settle wait in `native/tests/gpu_gate_device_driver.cpp` (user rulings 2026-10-24: R5 and R11).
- Polling tests become non-polling through a small production completion signal and an injectable clock for the tier-two debounce (user ruling 2026-10-24, R4).
- The phone group stays in the default run, runs concurrently with the host groups, and uses a prebuilt Android build (the run never builds Android). With several phones attached, the first authorized one is used (user ruling 2026-10-24, R1).
- The device staging directory (staged binaries, samples, Vulkan pipeline cache) persists across runs and is deleted only by the explicit `--clean-device` step. The first run after it (about 91 s, cold Vulkan pipelines) may exceed the budget; later runs must not (user rulings 2026-10-24: R13 and R16).
- The forced-discrete-GPU mode runs only on Windows and Linux; macOS and Android run the default mode only (user-authorized platform-specific test execution, ruling 2026-10-24, R14).
- The stage-4 orientation test does not run a CPU reference orientation of full-size frames; orientation is checked on the GPU path, and no Metal-only test remains (user rulings 2026-10-23 D14 and 2026-10-24 R12).
- The slot re-fault cost and the funnel call p95 checks of `test_idle_funnel` leave the suite and live in a perf-tools folder outside it; the real-bytes reclaim checks stay in the suite (user ruling 2026-10-24, R15).
- Ceyx dist-equivalence (CI layer 1 and prepush layers 2 and 3) is kept. The `--exclude-case` option and the docker test group do not exist (user ruling 2026-10-24: "按照建議處理 ok", R9).
- Test Python requirements are a tracked file, installed into the default interpreter, and the entry fails fast naming the missing module (user ruling 2026-10-24, R8).
- No test or test group is added to the suite without explicit user approval; one-off checks stay in scratch (test-suite contract 2026-10-24, out-of-scope item 2, and the standing user instruction that adding a test or group needs the user's approval).
