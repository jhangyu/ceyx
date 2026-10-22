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
