# halide_aot.cmake - AOT target strings and the AOT custom commands
#
# Extracted verbatim from native/CMakeLists.txt (pre-split lines 571-821)
# by the 2026-08-25 Ceyx restructure. Included via
# include() (not add_subdirectory()) so variable scope and target resolution
# stay identical to the monolith.
# =============================================================================
# AOT output directory and target string
# =============================================================================
if(DNG_CROSS_BUILD)
    if(NOT DNG_PREBUILT_AOT_DIR)
        message(FATAL_ERROR "DNG_CROSS_BUILD=ON requires DNG_PREBUILT_AOT_DIR to be set")
    endif()
    set(HALIDE_OUTPUT_DIR "${DNG_PREBUILT_AOT_DIR}")
else()
    set(HALIDE_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/halide_generated)
    file(MAKE_DIRECTORY ${HALIDE_OUTPUT_DIR})
endif()

# --- Platform-specific Halide AOT target strings ---
if(DNG_AOT_TARGET_OVERRIDE)
    set(AOT_TARGET "${DNG_AOT_TARGET_OVERRIDE}")
else()
    if(APPLE)
        set(AOT_TARGET "host-metal-no_asserts-no_bounds_query")
    elseif(ANDROID)
        # Strict Android Vulkan device contract: arm64-v8a Vulkan with Halide vk_int8/vk_int16/vk_int64.
        set(AOT_TARGET "arm-64-android-vulkan-vk_int8-vk_int16-vk_int64-no_asserts-no_bounds_query")
    elseif(WIN32)
        # W6a (2026-08-21, Windows port): same strict Vulkan device contract as
        # Android, x86-64 host. The pipeline has no CPU fallback route
        # (dng_pipeline.cpp requireGpuBackend), so a GPU feature is mandatory
        # rather than optional here.
        set(AOT_TARGET "x86-64-windows-vulkan-vk_int8-vk_int16-vk_int64-no_asserts-no_bounds_query")
    elseif(UNIX AND NOT APPLE)
        # Linux port (2026-08-28): native host Vulkan build, same strict device
        # contract as Android/Windows (vk_int8/vk_int16/vk_int64). `host` picks
        # the runner's own arch; the Halide Vulkan runtime dlopen's libvulkan.so.1
        # at runtime, so no Vulkan SDK is needed at build time. Must sit AFTER the
        # ANDROID arm — Android also matches UNIX AND NOT APPLE — so this branch is
        # Linux-desktop only. Selects the same "vulkan" backend as Android/Windows,
        # so DNG_STAGE4_SPLIT_KERNEL turns ON automatically (defined for every TU
        # below, after the AOT_TARGET selection).
        #
        # PORTABLE-BASELINE (2026-09-08): `host` is the second host-derived
        # codegen site in this build (the first is RawSpeed3's -march=native;
        # see cmake/generic_raw.cmake "PORTABLE-BASELINE"). Halide's `host` target
        # string expands to the *generator machine's* detected CPU features,
        # including avx512* on an AVX-512 GitHub runner — the same
        # "compiled for the builder, shipped to everyone" hazard in a second
        # place. Disassembly of the PUBLISHED v0.1.19 Linux .so found no EVEX
        # instructions in Halide-generated code (all 254 hits were
        # rawspeed/pugixml symbols), so this is a LATENT hazard, not the
        # observed SIGILL cause — pinned anyway, because the AVX-512 gate in
        # .github/workflows/linux_build.yml can only prove the builder of the
        # day emitted nothing, never that a future runner will not.
        # sse41 is the floor deliberately: every heavy kernel runs on Vulkan
        # here, the CPU codegen is glue, and the evidence above says the CPU
        # feature set makes no practical difference to what gets emitted.
        # Other Linux hosts keep `host` — no published artifact exists for
        # them, so there is no baseline to pin to.
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
            set(AOT_TARGET "x86-64-linux-sse41-vulkan-vk_int8-vk_int16-vk_int64-no_asserts-no_bounds_query")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
            # Same portable-baseline reasoning as the x86_64 branch: pin the
            # ARMv8.0 floor instead of the builder's detected `host` features
            # (dotprod/fp16/sve ...), so the artifact runs off the build machine.
            set(AOT_TARGET "arm-64-linux-vulkan-vk_int8-vk_int16-vk_int64-no_asserts-no_bounds_query")
        else()
            set(AOT_TARGET "host-vulkan-vk_int8-vk_int16-vk_int64-no_asserts-no_bounds_query")
        endif()
    else()
        set(AOT_TARGET "host-no_asserts-no_bounds_query")
    endif()
endif()
message(STATUS "Halide AOT target: ${AOT_TARGET}")

# W6b (2026-08-21, Windows port, risk R8): Halide names AOT static-library
# outputs after the *target* platform, not the host — `.a` on POSIX and `.lib`
# for windows targets (see
# third_party/halide/lib/cmake/HalideHelpers/HalideGeneratorHelpers.cmake).
# Every AOT artifact path below therefore goes through this variable; a literal
# ".a" left anywhere in the AOT/link blocks is a missing-file link error on
# Windows whose message points at the build directory, not at this file.
if(AOT_TARGET MATCHES "windows")
    set(DNG_AOT_LIB_EXT ".lib")
else()
    set(DNG_AOT_LIB_EXT ".a")
endif()

# W7 (2026-08-21, Windows port, risk R2): the three-channel-split Stage4 kernel
# (dng_render_stage4_split) exists to dodge the Halide v21 SPIR-V Tuple R==G
# bug — a *Vulkan* codegen defect, not an Android platform trait. Select it by
# the AOT target's backend instead of by platform, so Windows-Vulkan inherits
# the same workaround. Android is unaffected: both its presets resolve
# AOT_TARGET to a string containing "vulkan", exactly the cases the previous
# `ANDROID OR override MATCHES "android"` condition covered.
if(AOT_TARGET MATCHES "vulkan")
    set(DNG_STAGE4_SPLIT_KERNEL ON)
else()
    set(DNG_STAGE4_SPLIT_KERNEL OFF)
endif()
message(STATUS "Halide AOT lib extension: ${DNG_AOT_LIB_EXT}; Stage4 split kernel: ${DNG_STAGE4_SPLIT_KERNEL}")

# Halide runtime: generated for the AOT target minus its Vulkan features, so
# the generated runtime carries no Vulkan module; the `halide_runtime` library
# (below, after the AOT commands) supplies the single Vulkan module from
# native/halide_runtime_fork whenever the AOT target uses the Vulkan backend.
# Selected by the AOT target's backend, like DNG_STAGE4_SPLIT_KERNEL above.
string(REGEX REPLACE "-(vulkan|vk_int8|vk_int16|vk_int64)" "" DNG_HALIDE_RUNTIME_AOT_TARGET "${AOT_TARGET}")
if(AOT_TARGET MATCHES "windows")
    set(DNG_HALIDE_RUNTIME_OBJECT ${HALIDE_OUTPUT_DIR}/halide_runtime.obj)
else()
    set(DNG_HALIDE_RUNTIME_OBJECT ${HALIDE_OUTPUT_DIR}/halide_runtime.o)
endif()

# Single source of truth for the Stage4 kernel-variant macro (2026-10-02):
# every native TU (the library and every test target) sees
# DNG_STAGE4_SPLIT_KERNEL=1 exactly when this variable is ON -- the same
# variable that selects the linked Stage4 archives in cmake/ffi.cmake and
# cmake/tests.cmake. C++ must not re-derive it from platform macros.
if(DNG_STAGE4_SPLIT_KERNEL)
    add_compile_definitions(DNG_STAGE4_SPLIT_KERNEL=1)
endif()

# Stage4 render uses same base target with -no_runtime (fixes hardcoded Metal bug)
# Route A adoption (P16, 2026-06-12): the macOS Metal production Stage4 render is
# pinned to IEEE stepwise via strict_float so its output is byte-exact against the
# -ffp-contract=off SDK render reference (dng_reference.cpp, see below). The Android
# Vulkan target is intentionally left unchanged — Halide v21 Vulkan
# unstrictify_float() drops strict semantics, making strict_float a no-op there
# (documented semantic gap; Android re-verified in W7 integration). Generic host
# CPU build also unchanged.
if(APPLE AND NOT ANDROID AND NOT (DNG_AOT_TARGET_OVERRIDE AND DNG_AOT_TARGET_OVERRIDE MATCHES "android"))
    set(DNG_RENDER_STAGE4_AOT_TARGET "${AOT_TARGET}-strict_float-no_runtime")
else()
    set(DNG_RENDER_STAGE4_AOT_TARGET "${AOT_TARGET}-no_runtime")
endif()
set(DNG_RENDER_STAGE4_ANDROID_DIAG_STAGE "-1" CACHE STRING
    "Android Stage4 diagnostic stage (-1 full render)")

# =============================================================================
# AOT custom commands (only when NOT cross-building — cross-build uses prebuilt)
# =============================================================================
if(NOT DNG_CROSS_BUILD)

# Completeness accumulator (2026-08-28). Every AOT archive declared below
# appends itself here, under whatever conditional it is declared in. The
# stage-1 target (DNG_HOST_GENERATORS_ONLY, used by every two-stage
# cross-compile) is derived from this list instead of a hand-written copy.
#
# Why: the previous literal list had drifted. It named
# dng_render_stage4_scaled (an archive nothing linked; deleted 2026-10-02) while OMITTING
# dng_render_stage4_scaled_preavg, which cmake/ffi.cmake links into the
# shipped library on the non-split branch. Every cross-compile that existed
# at the time resolved to a Vulkan target (Android/Linux/Windows), where the
# split kernel is linked and preavg deliberately is not -- so the gap could
# not surface until the first non-split (macOS/Metal x86_64) cross build.
# Deriving the list removes the class of bug, not just this instance.
set(DNG_AOT_DECLARED_OUTPUTS "")

# Every AOT generator command emits Halide's default outputs plus the lowered
# statement (stmt), which the GPU producer-width check below reads. A generator
# command without ${DNG_AOT_EMIT} has no .stmt and fails that check by name.
set(DNG_AOT_EMIT -e c_header,static_library,registration,stmt)

# W6 M-4: Standalone Halide runtime replaces legacy dng_pipeline.a runtime anchor.
# Any generator binary can emit the runtime via `-r`; we use dng_demosaic_generator.
# Emitted as an object (DNG_HALIDE_RUNTIME_OBJECT) for the runtime target
# without its Vulkan module; the `halide_runtime` library below adds the forked
# Vulkan module (native/halide_runtime_fork/README.md).
add_custom_command(
    OUTPUT ${DNG_HALIDE_RUNTIME_OBJECT}
    COMMAND dng_demosaic_generator -r halide_runtime -e object -o ${HALIDE_OUTPUT_DIR} target=${DNG_HALIDE_RUNTIME_AOT_TARGET}
    DEPENDS dng_demosaic_generator
    COMMENT "Generating standalone Halide runtime..."
)
add_custom_target(halide_runtime_target DEPENDS ${DNG_HALIDE_RUNTIME_OBJECT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${DNG_HALIDE_RUNTIME_OBJECT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/rectilinear_warp${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/rectilinear_warp.h ${HALIDE_OUTPUT_DIR}/rectilinear_warp.stmt
    COMMAND rectilinear_warp_generator -g rectilinear_warp -f rectilinear_warp ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${AOT_TARGET}-no_runtime
    DEPENDS rectilinear_warp_generator
    COMMENT "Generating Halide AOT Rectilinear Warp..."
)
add_custom_target(dng_warp_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/rectilinear_warp${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/rectilinear_warp${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear.h ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear.stmt
    COMMAND dng_demosaic_generator -g dng_demosaic_bilinear -f dng_demosaic_bilinear ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${AOT_TARGET}-no_runtime
    DEPENDS dng_demosaic_generator
    COMMENT "Generating Halide AOT Stage3 Demosaic..."
)
add_custom_target(dng_demosaic_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT})

# Generic-RAW fused normalize + Bayer demosaic AOT kernel.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic.h ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic.stmt
    COMMAND raw_bayer_demosaic_generator -g raw_bayer_demosaic -f raw_bayer_demosaic
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${AOT_TARGET}-no_runtime
    DEPENDS raw_bayer_demosaic_generator
    COMMENT "Generating Halide AOT generic Bayer normalize+demosaic..."
)
add_custom_target(raw_bayer_demosaic_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT})

# Fused Bayer demosaic + Stage-4 render AOT kernel. Uses
# DNG_RENDER_STAGE4_AOT_TARGET (not AOT_TARGET) because the fused kernel
# emits the final RGBA8 and must match Stage-4's strict_float form.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render.h ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render.stmt
    COMMAND raw_bayer_fused_render_generator -g raw_bayer_fused_render -f raw_bayer_fused_render
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS raw_bayer_fused_render_generator
    COMMENT "Generating Halide AOT fused Bayer demosaic+render..."
)
add_custom_target(raw_bayer_fused_render_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render${DNG_AOT_LIB_EXT})

# The yuv420 output variant of the fused kernel above.
# Emitted from the SAME generator binary via -g/-f, exactly like the Stage-4
# yuv420 variants, so raw_bayer_fused_render itself stays byte-identical (its
# hash is a pinned gate artifact). Unconditional and target-identical to its
# rgba8 sibling: which FORMAT a decode uses is the host choosing an entry, never
# a kernel branch and never a platform test.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420.h ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420.stmt
    COMMAND raw_bayer_fused_render_generator -g raw_bayer_fused_render_yuv420 -f raw_bayer_fused_render_yuv420
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS raw_bayer_fused_render_generator
    COMMENT "Generating Halide AOT fused Bayer demosaic+render (yuv420 planes)..."
)
add_custom_target(raw_bayer_fused_render_yuv420_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT})

# X-Trans fusion (2026-10-02): fused X-Trans demosaic + Stage-4 render, rgba8
# and yuv420 entries from ONE generator binary. DNG_RENDER_STAGE4_AOT_TARGET
# (not AOT_TARGET) for the same reason as the Bayer pair above: it emits the
# final output and must match Stage-4's strict_float form.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render.h ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render.stmt
    COMMAND raw_xtrans_fused_render_generator -g raw_xtrans_fused_render -f raw_xtrans_fused_render
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS raw_xtrans_fused_render_generator
    COMMENT "Generating Halide AOT fused X-Trans demosaic+render..."
)
add_custom_target(raw_xtrans_fused_render_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420.h ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420.stmt
    COMMAND raw_xtrans_fused_render_generator -g raw_xtrans_fused_render_yuv420 -f raw_xtrans_fused_render_yuv420
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS raw_xtrans_fused_render_generator
    COMMENT "Generating Halide AOT fused X-Trans demosaic+render (yuv420 planes)..."
)
add_custom_target(raw_xtrans_fused_render_yuv420_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT})

# Foveon fusion (2026-10-02): fused X3F linear-RGB normalize + Stage-4 render.
# DNG_RENDER_STAGE4_AOT_TARGET for the same reason as the Bayer-fused kernel:
# it emits the final pixels and must match Stage-4's strict_float form.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render.h ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render.stmt
    COMMAND raw_linear_rgb_fused_render_generator -g raw_linear_rgb_fused_render -f raw_linear_rgb_fused_render
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS raw_linear_rgb_fused_render_generator
    COMMENT "Generating Halide AOT fused linear-RGB (X3F) normalize+render..."
)
add_custom_target(raw_linear_rgb_fused_render_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420.h ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420.stmt
    COMMAND raw_linear_rgb_fused_render_generator -g raw_linear_rgb_fused_render_yuv420 -f raw_linear_rgb_fused_render_yuv420
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS raw_linear_rgb_fused_render_generator
    COMMENT "Generating Halide AOT fused linear-RGB (X3F) normalize+render (yuv420 planes)..."
)
add_custom_target(raw_linear_rgb_fused_render_yuv420_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT})

# THE FUSED FAMILY, AS ONE NAME.
#
# runRenderStage4HalideAotFromDevice dispatches BOTH fused entries from the
# same function, so anything that links one must link the other or it fails to
# link at all -- which is what happened when the yuv420 entry was added and the
# eight hand-maintained copies of the rgba8 archive path in tests.cmake were
# not updated with it. These two variables exist so the family has ONE
# declaration site: a future third fused entry is added here and every consumer
# picks it up, instead of the maintainer having to find eight lists.
# The family now spans formats (Bayer + X-Trans, 2026-10-02); the name is kept
# because renaming it would churn 8 consumers + 8 TARGET guards for no
# behaviour change.
set(DNG_FUSED_BAYER_AOT_LIBS
    ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT})
set(DNG_FUSED_BAYER_AOT_TARGETS
    raw_bayer_fused_render_aot_target
    raw_bayer_fused_render_yuv420_aot_target
    raw_xtrans_fused_render_aot_target
    raw_xtrans_fused_render_yuv420_aot_target
    raw_linear_rgb_fused_render_aot_target
    raw_linear_rgb_fused_render_yuv420_aot_target)

# Generic-RAW fused normalize + X-Trans demosaic AOT kernel.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic.h ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic.stmt
    COMMAND raw_xtrans_demosaic_generator -g raw_xtrans_demosaic -f raw_xtrans_demosaic
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${AOT_TARGET}-no_runtime
    DEPENDS raw_xtrans_demosaic_generator
    COMMENT "Generating Halide AOT generic X-Trans normalize+demosaic..."
)
add_custom_target(raw_xtrans_demosaic_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT})

# Generic-RAW linear-RGB normalize-only AOT kernel (no demosaic).
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize.h ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize.stmt
    COMMAND raw_linear_rgb_normalize_generator -g raw_linear_rgb_normalize -f raw_linear_rgb_normalize
            ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${AOT_TARGET}-no_runtime
    DEPENDS raw_linear_rgb_normalize_generator
    COMMENT "Generating Halide AOT generic linear-RGB normalize..."
)
add_custom_target(raw_linear_rgb_normalize_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp.h ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp.stmt
    COMMAND dng_demosaic_warp_generator -g dng_demosaic_warp -f dng_demosaic_warp ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${AOT_TARGET}-no_runtime
    DEPENDS dng_demosaic_warp_generator
    COMMENT "Generating Halide AOT Stage3 Demosaic+Warp..."
)
add_custom_target(dng_demosaic_warp_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4.stmt
    COMMAND dng_render_generator -g dng_render_stage4 -f dng_render_stage4 ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS dng_render_generator
    COMMENT "Generating Halide AOT Stage4 Render..."
)
add_custom_target(dng_render_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT})

# Sized decode (targetWidth): the box-filter-downscaling Stage4 variant that
# averages the Stage3 source BEFORE the colour math. Emitted from the SAME
# generator binary via -g/-f, so dng_render_stage4 itself stays byte-identical
# (its output SHAs are pinned gate artifacts).
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg.stmt
    COMMAND dng_render_generator -g dng_render_stage4_scaled_preavg -f dng_render_stage4_scaled_preavg ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS dng_render_generator
    COMMENT "Generating Halide AOT Stage4 Render (box-filter scaled, pre-average)..."
)
add_custom_target(dng_render_scaled_preavg_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT})

# The yuv420 output variant of the pre-average SCALED kernel —
# the missing cross of the geometry axis (above) with the format axis (below).
# Halcyon requests yuv420 at max_dim=2800, so every RAW larger than that is a
# scaled yuv420 request; without this archive the host had to refuse them all
# (kRawErrKernelFailed / -208). Emitted from the SAME generator binary via
# -g/-f, exactly like every variant around it, so dng_render_stage4 itself stays
# byte-identical (its output SHAs are pinned gate artifacts).
# Declared unconditionally, matching its RGBA8 sibling above; which family a
# build DISPATCHES is decided by DNG_STAGE4_SPLIT_KERNEL at link time.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420.stmt
    COMMAND dng_render_generator -g dng_render_stage4_scaled_preavg_yuv420 -f dng_render_stage4_scaled_preavg_yuv420 ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS dng_render_generator
    COMMENT "Generating Halide AOT Stage4 Render (box-filter scaled, pre-average, yuv420 planes)..."
)
add_custom_target(dng_render_scaled_preavg_yuv420_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT})

# The yuv420 output variant of the non-split Stage-4 kernel
# (Metal family). Emitted from the SAME generator binary via -g/-f,
# exactly like the scaled variants above, so dng_render_stage4 itself stays
# byte-identical (its output SHAs are pinned gate artifacts).
# Unconditional, matching dng_render_stage4 above: which of the two Stage-4
# families a build DISPATCHES is decided by DNG_STAGE4_SPLIT_KERNEL, and the
# format is decided by which entry the host calls — never by a kernel branch.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420.stmt
    COMMAND dng_render_generator -g dng_render_stage4_yuv420 -f dng_render_stage4_yuv420 ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
    DEPENDS dng_render_generator
    COMMENT "Generating Halide AOT Stage4 Render (yuv420 planes)..."
)
add_custom_target(dng_render_yuv420_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT})

# Vulkan three-channel-split Stage4 generator (was Android-only; see
# the DNG_STAGE4_SPLIT_KERNEL note above).
# Eliminates Tuple + dim(2) codegen that triggers Halide v21 SPIR-V R==G bug.
if(DNG_STAGE4_SPLIT_KERNEL)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split.stmt
        COMMAND dng_render_generator -g dng_render_stage4_split -f dng_render_stage4_split ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET} diag_stage=${DNG_RENDER_STAGE4_ANDROID_DIAG_STAGE}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (Android 3-channel split)..."
    )
    add_custom_target(dng_render_android_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split${DNG_AOT_LIB_EXT})

    # P14-W4-4 GO/NO-GO probe: isolated interleaved flat-1D src-read AOT.
    # Separate kernel/signature; does not touch the production Stage4 kernel.
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_probe${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_probe.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_probe.stmt
        COMMAND dng_render_generator -g dng_render_stage4_split_probe -f dng_render_stage4_split_probe ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render PROBE (Android interleaved-src go/no-go)..."
    )
    add_custom_target(dng_render_android_probe_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_probe${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_probe${DNG_AOT_LIB_EXT})

    # The yuv420 output variant of the split Stage-4 kernel
    # (Vulkan family). Same colour header and the SAME plane-write
    # helper as the non-split variant above; the two differ only in where the
    # RGB comes from, which is the whole point of the shared helper.
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420.stmt
        COMMAND dng_render_generator -g dng_render_stage4_split_yuv420 -f dng_render_stage4_split_yuv420 ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET} diag_stage=${DNG_RENDER_STAGE4_ANDROID_DIAG_STAGE}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (3-channel split, yuv420 planes)..."
    )
    add_custom_target(dng_render_split_yuv420_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420${DNG_AOT_LIB_EXT})

    # The SCALED (sized decode) pair of the split family: the split
    # counterparts of dng_render_stage4_scaled_preavg and its yuv420 sibling,
    # built on the same box-filter definition, so a sized request stays on the
    # device route on Vulkan instead of being refused.
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled.stmt
        COMMAND dng_render_generator -g dng_render_stage4_split_scaled -f dng_render_stage4_split_scaled ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET} diag_stage=${DNG_RENDER_STAGE4_ANDROID_DIAG_STAGE}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (3-channel split, box-filter scaled)..."
    )
    add_custom_target(dng_render_split_scaled_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled${DNG_AOT_LIB_EXT})

    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420.h ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420.stmt
        COMMAND dng_render_generator -g dng_render_stage4_split_scaled_yuv420 -f dng_render_stage4_split_scaled_yuv420 ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR} target=${DNG_RENDER_STAGE4_AOT_TARGET} diag_stage=${DNG_RENDER_STAGE4_ANDROID_DIAG_STAGE}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (3-channel split, box-filter scaled, yuv420 planes)..."
    )
    add_custom_target(dng_render_split_scaled_yuv420_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420${DNG_AOT_LIB_EXT})
endif()

# MapPolynomial AOT (Stage 2 OpcodeList2 GPU).
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial.h ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial.stmt
    COMMAND dng_opcode_polynomial_generator -g dng_opcode_polynomial
        -f dng_opcode_polynomial ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR}
        target=${AOT_TARGET}-no_runtime
    DEPENDS dng_opcode_polynomial_generator
    COMMENT "Generating Halide AOT Stage2 OpcodeList2 MapPolynomial..."
)
add_custom_target(dng_opcode_polynomial_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3.h ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3.stmt
    COMMAND dng_opcode_polynomial3_generator -g dng_opcode_polynomial3
        -f dng_opcode_polynomial3 ${DNG_AOT_EMIT} -o ${HALIDE_OUTPUT_DIR}
        target=${AOT_TARGET}-no_runtime
    DEPENDS dng_opcode_polynomial3_generator
    COMMENT "Generating Halide AOT Stage2 OpcodeList2 batched MapPolynomial..."
)
add_custom_target(dng_opcode_polynomial3_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3${DNG_AOT_LIB_EXT})

# GPU producer-width rule (RawBayerDemosaicGenerator.cpp rule 2): every
# GPU-shared (Workgroup) producer of every declared AOT kernel is >= 32 bits
# wide, read from the lowered statements (scripts/check_gpu_producer_width.py).
# Derived from DNG_AOT_DECLARED_OUTPUTS, so a future kernel is covered by
# declaring it. The runtime object has no pipeline and is skipped.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(DNG_AOT_STATEMENTS "")
foreach(declared_output IN LISTS DNG_AOT_DECLARED_OUTPUTS)
    if(NOT declared_output STREQUAL DNG_HALIDE_RUNTIME_OBJECT)
        get_filename_component(declared_name ${declared_output} NAME_WE)
        list(APPEND DNG_AOT_STATEMENTS ${HALIDE_OUTPUT_DIR}/${declared_name}.stmt)
    endif()
endforeach()
set(DNG_GPU_PRODUCER_WIDTH_STAMP ${CMAKE_CURRENT_BINARY_DIR}/gpu_producer_width.stamp)
add_custom_command(
    OUTPUT ${DNG_GPU_PRODUCER_WIDTH_STAMP}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_gpu_producer_width.py
            --stamp ${DNG_GPU_PRODUCER_WIDTH_STAMP} ${DNG_AOT_STATEMENTS}
    DEPENDS ${DNG_AOT_STATEMENTS} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_gpu_producer_width.py
    COMMENT "Checking GPU-shared producer widths (>= 32 bits)"
)
add_custom_target(gpu_producer_width_check DEPENDS ${DNG_GPU_PRODUCER_WIDTH_STAMP})

# When building host generators only (Stage 1), pull AOT targets into ALL
# so `cmake --build` actually runs the generators.
if(DNG_HOST_GENERATORS_ONLY)
    # Complete by construction: this is exactly the set of AOT archives this
    # configure declared, so stage 1 cannot omit something stage 2 links.
    add_custom_target(dng_all_aot ALL DEPENDS ${DNG_AOT_DECLARED_OUTPUTS})
    add_dependencies(dng_all_aot gpu_producer_width_check)
    message(STATUS "Stage-1 AOT set (${DNG_AOT_DECLARED_OUTPUTS})")
endif()

endif() # NOT DNG_CROSS_BUILD (AOT custom commands)

# =============================================================================
# ONE declaration per AOT link family.
#
# Consumers: cmake/ffi.cmake (the shipped library's link list and
# add_dependencies) and the statically linked test helpers in cmake/tests.cmake.
#
# Declared AFTER the `if(NOT DNG_CROSS_BUILD)` block on purpose: the *_LIBS
# paths are exactly what a cross build links from DNG_PREBUILT_AOT_DIR, so they
# must exist there too. The *_TARGETS names exist only when NOT
# DNG_CROSS_BUILD; every consumer keeps its add_dependencies() under that
# guard (or inside the host-only section), as before.
#
# Order inside each *_LIBS list IS the link order: static archive order decides
# which duplicate symbol wins. Append; never sort.
#
# DNG_FUSED_BAYER_AOT_LIBS/_TARGETS deliberately stay inside the block above:
# moving them out would make the Android cross test targets start linking the
# fused archives, which is a link change, not a refactor.
# =============================================================================

# The linked Halide runtime: the generated runtime object plus, on the Vulkan
# backend, the forked Vulkan module (native/halide_runtime_fork/README.md).
# Built by the TARGET toolchain, so a two-stage cross build compiles the fork
# in stage 2 from stage 1's prebuilt runtime object. Every consumer links the
# `halide_runtime` target name.
if(NOT DNG_HOST_GENERATORS_ONLY)
    add_library(halide_runtime STATIC ${DNG_HALIDE_RUNTIME_OBJECT})
    set_source_files_properties(${DNG_HALIDE_RUNTIME_OBJECT} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    set_target_properties(halide_runtime PROPERTIES LINKER_LANGUAGE CXX)
    if(NOT DNG_CROSS_BUILD)
        # Every AOT consumer links halide_runtime, so no kernel ships without
        # the producer-width check having passed.
        add_dependencies(halide_runtime halide_runtime_target gpu_producer_width_check)
    endif()
    if(AOT_TARGET MATCHES "vulkan")
        set(DNG_VULKAN_FORK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/halide_runtime_fork)
        target_sources(halide_runtime PRIVATE ${DNG_VULKAN_FORK_DIR}/vulkan.cpp)
        # Quoted includes resolve to the fork's patched headers first, then
        # the pristine upstream copies. <vulkan/vulkan.h> comes from the
        # platform's Vulkan headers (NDK sysroot, Vulkan SDK, libvulkan-dev).
        target_include_directories(halide_runtime PRIVATE ${DNG_VULKAN_FORK_DIR} ${DNG_VULKAN_FORK_DIR}/upstream)
        if(WIN32 AND DEFINED ENV{VULKAN_SDK})
            target_include_directories(halide_runtime PRIVATE "$ENV{VULKAN_SDK}/Include")
        endif()
        # Halide runtime build environment: runtime_internal.h rejects hosted
        # compiles; COMPILING_HALIDE_RUNTIME selects the runtime typedefs.
        target_compile_definitions(halide_runtime PRIVATE COMPILING_HALIDE_RUNTIME)
        # Consumers call the fork's pipeline-cache entries only on this backend.
        target_compile_definitions(halide_runtime INTERFACE CEYX_HALIDE_VULKAN_BACKEND=1)
        if(MSVC)
            target_compile_options(halide_runtime PRIVATE /clang:-ffreestanding /GR-)
        else()
            target_compile_options(halide_runtime PRIVATE -ffreestanding -fno-exceptions -fno-rtti)
        endif()
    endif()
endif()

set(DNG_PIPELINE_AOT_LIBS
    halide_runtime
    ${HALIDE_OUTPUT_DIR}/dng_demosaic_bilinear${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/rectilinear_warp${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_opcode_polynomial3${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT})
set(DNG_PIPELINE_AOT_TARGETS
    halide_runtime_target
    dng_demosaic_aot_target
    dng_demosaic_warp_aot_target
    dng_warp_aot_target
    dng_render_aot_target
    dng_render_yuv420_aot_target
    dng_opcode_polynomial_aot_target
    dng_opcode_polynomial3_aot_target
    raw_bayer_demosaic_aot_target
    raw_bayer_fused_render_aot_target
    raw_bayer_fused_render_yuv420_aot_target
    raw_xtrans_fused_render_aot_target
    raw_xtrans_fused_render_yuv420_aot_target
    raw_xtrans_demosaic_aot_target
    raw_linear_rgb_normalize_aot_target
    raw_linear_rgb_fused_render_aot_target
    raw_linear_rgb_fused_render_yuv420_aot_target)
# Non-split Stage-4 family (macOS/Metal): the pre-average scaled kernel and its
# yuv420 sibling, always linked together.
set(DNG_STAGE4_NONSPLIT_AOT_LIBS
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT})
set(DNG_STAGE4_NONSPLIT_AOT_TARGETS
    dng_render_scaled_preavg_aot_target
    dng_render_scaled_preavg_yuv420_aot_target)
# Split Stage-4 family (Vulkan): the three-channel-split kernel, its yuv420
# sibling, and the scaled pair.
set(DNG_STAGE4_SPLIT_AOT_LIBS
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420${DNG_AOT_LIB_EXT})
set(DNG_STAGE4_SPLIT_AOT_TARGETS
    dng_render_android_aot_target
    dng_render_split_yuv420_aot_target
    dng_render_split_scaled_aot_target
    dng_render_split_scaled_yuv420_aot_target)

# Metal backend: every AOT kernel module ships precompiled. The build compiles
# each linked archive's Metal source to a metallib with the offline Metal
# toolchain (`xcrun metal` / `xcrun metallib`, required on every macOS build
# host) and embeds them in the `halide_runtime` library;
# src/pipeline/metal_kernel_library_loader.cpp replaces the runtime's
# source compilation with a lookup in that table. The loader is an INTERFACE
# source, so every image that links `halide_runtime` compiles it in directly
# (a static-archive member would only be loaded if something referenced it,
# and the runtime's own weak definition already satisfies the reference).
# Cross builds read the prebuilt archives the same way.
if(AOT_TARGET MATCHES "metal" AND NOT DNG_HOST_GENERATORS_ONLY)
    set(DNG_METAL_KERNEL_ARCHIVES ${DNG_PIPELINE_AOT_LIBS} ${DNG_STAGE4_NONSPLIT_AOT_LIBS})
    list(REMOVE_ITEM DNG_METAL_KERNEL_ARCHIVES halide_runtime)
    set(DNG_METAL_KERNEL_DIR ${CMAKE_CURRENT_BINARY_DIR}/metal_kernel_libraries)
    set(DNG_METAL_KERNEL_TABLE ${DNG_METAL_KERNEL_DIR}/metal_kernel_libraries.cpp)
    add_custom_command(
        OUTPUT ${DNG_METAL_KERNEL_TABLE}
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_metal_kernel_libraries.py
                --output ${DNG_METAL_KERNEL_TABLE} --work-dir ${DNG_METAL_KERNEL_DIR}
                --deployment-target ${CMAKE_OSX_DEPLOYMENT_TARGET}
                ${DNG_METAL_KERNEL_ARCHIVES}
        DEPENDS ${DNG_METAL_KERNEL_ARCHIVES}
                ${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_metal_kernel_libraries.py
        COMMENT "Precompiling the Halide AOT Metal kernels to metallibs..."
    )
    target_sources(halide_runtime PRIVATE ${DNG_METAL_KERNEL_TABLE})
    target_include_directories(halide_runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/pipeline)
    # The persisted MTLBinaryArchive (src/pipeline/metal_pipeline_archive.cpp),
    # the Metal counterpart of the Vulkan fork's pipeline cache, rides the
    # same INTERFACE route; consumers call it only on this backend.
    target_sources(halide_runtime INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/pipeline/metal_kernel_library_loader.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/pipeline/metal_pipeline_archive.cpp)
    target_compile_definitions(halide_runtime INTERFACE CEYX_HALIDE_METAL_BACKEND=1)
    if(NOT DNG_CROSS_BUILD)
        # Archives are finished before halide_runtime builds, so its copy of
        # their generation rules never runs a second time.
        add_dependencies(halide_runtime ${DNG_PIPELINE_AOT_TARGETS} ${DNG_STAGE4_NONSPLIT_AOT_TARGETS})
    endif()
endif()
