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
- Every native symbol lookup in the Dart bindings is mandatory (orchestrator decision under the 2026-10-23 cleanup contract: the plugin is unreleased and Halcyon consumes it by path). A library missing any looked-up symbol fails when the bindings are constructed; there is no per-feature availability fallback. A library that cannot be loaded at all ends as CeyxPoolUnavailableException, which Halcyon handles as a logged permanent miss; Halcyon's startup yuv420 capability check is deleted. Consequence: a DNG_ENABLE_GENERIC_RAW=OFF build lacks the raw_* and ceyx_yuv420_to_rgba8 exports, so the whole plugin is unusable with it, not only RAW decode (the option's fate is pending a user decision). Verification: gen_export_manifest.py --check and assert_exports.py green on the built library.
