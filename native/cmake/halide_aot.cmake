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
        set(AOT_TARGET "host-metal-no_asserts")
    elseif(ANDROID)
        # Strict Android Vulkan device contract, the same for every shipped ABI
        # (arm64-v8a, x86_64): Halide vk_int8/vk_int16/vk_int64/vk_float16.
        if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
            set(DNG_ANDROID_HALIDE_ARCHITECTURE "arm-64")
        elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
            set(DNG_ANDROID_HALIDE_ARCHITECTURE "x86-64")
        else()
            message(FATAL_ERROR "No Halide Android AOT architecture for CMAKE_SYSTEM_PROCESSOR='${CMAKE_SYSTEM_PROCESSOR}' (ANDROID_ABI='${ANDROID_ABI}'); shipped ABIs are arm64-v8a (aarch64) and x86_64")
        endif()
        set(AOT_TARGET "${DNG_ANDROID_HALIDE_ARCHITECTURE}-android-vulkan-vk_int8-vk_int16-vk_int64-vk_float16-no_asserts")
    elseif(WIN32)
        # W6a (2026-08-21, Windows port): same strict Vulkan device contract as
        # Android, x86-64 host. The pipeline has no CPU fallback route
        # (dng_pipeline.cpp requireGpuBackend), so a GPU feature is mandatory
        # rather than optional here.
        set(AOT_TARGET "x86-64-windows-vulkan-vk_int8-vk_int16-vk_int64-vk_float16-no_asserts")
    elseif(UNIX AND NOT APPLE)
        # Linux port (2026-08-28): native host Vulkan build, same strict device
        # contract as Android/Windows (vk_int8/vk_int16/vk_int64/vk_float16). `host` picks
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
            set(AOT_TARGET "x86-64-linux-sse41-vulkan-vk_int8-vk_int16-vk_int64-vk_float16-no_asserts")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
            # Same portable-baseline reasoning as the x86_64 branch: pin the
            # ARMv8.0 floor instead of the builder's detected `host` features
            # (dotprod/fp16/sve ...), so the artifact runs off the build machine.
            set(AOT_TARGET "arm-64-linux-vulkan-vk_int8-vk_int16-vk_int64-vk_float16-no_asserts")
        else()
            set(AOT_TARGET "host-vulkan-vk_int8-vk_int16-vk_int64-vk_float16-no_asserts")
        endif()
    else()
        # Every generator has a GPU schedule only; a target without metal or
        # vulkan has no schedule to build.
        message(FATAL_ERROR "No Halide GPU AOT target for CMAKE_SYSTEM_NAME='${CMAKE_SYSTEM_NAME}' (expected macOS, Android, Windows or Linux); pass -DDNG_AOT_TARGET_OVERRIDE=<target with metal or vulkan>")
    endif()
endif()
if(NOT AOT_TARGET MATCHES "-(metal|vulkan)(-|$)")
    message(FATAL_ERROR "Halide AOT target '${AOT_TARGET}' has no metal or vulkan feature; every generator has a GPU schedule only")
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
# (dng_render_stage4_split) exists to dodge the Halide SPIR-V Tuple R==G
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
string(REGEX REPLACE "-(vulkan|vk_int8|vk_int16|vk_int64|vk_float16)" "" DNG_HALIDE_RUNTIME_AOT_TARGET "${AOT_TARGET}")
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

# Every AOT kernel (Stage 2 opcodes, Stage 3 demosaic/warp, Stage 4 render) is
# generated for this one target: the base target with -no_runtime and
# strict_float. Halide >= 22 writes `#pragma METAL fp math_mode(fast)` into
# every Metal module built without strict_float (CodeGen_Metal_Dev.cpp,
# upstream #8900); that pragma overrides the runtime's setFastMathEnabled:false
# and the offline -fno-fast-math, and moved raw_xtrans_demosaic output by 1 LSB.
# strict_float makes Metal write math_mode(safe) instead.
# strict_float on EVERY target (user ruling 2026-11-21: Stage 4 byte-identical to
# the -ffp-contract=off SDK render reference on Metal and every Vulkan device).
# Halide applies strict_float before simplification (the float ops become strict
# intrinsics), so it removes the simplifier's float rewrites on every backend --
# e.g. `x * (y * c) -> (x * y) * c` reordered the Stage 4 hue scale and moved
# bytes on Vulkan. The Vulkan backend turns the intrinsics back into plain ops
# only when it writes SPIR-V; the runtime fork then adds NoContraction to every
# float add/sub/mul plus the float-controls execution modes the device reports
# (native/halide_runtime_fork/ceyx_spirv_strict_float.h). The Stage 4 division
# helper (dng_render_stage4_expr.h, divide_correctly_rounded) is exact only
# under strict_float.
set(GPU_STRICT_FLOAT_AOT_TARGET "${AOT_TARGET}-strict_float-no_runtime")

# Stage 2 linearize: one generator (native/generators/DngLinearizeGenerator.cpp),
# six archives dng_linearize_<input>_<layout>. <short>=<input_type GeneratorParam>.
set(DNG_LINEARIZE_AOT_INPUTS u16=uint16 u32=uint32 f32=float32)
set(DNG_LINEARIZE_AOT_LAYOUTS mosaic interleaved)
set(DNG_LINEARIZE_AOT_NAMES "")
foreach(_dng_linearize_input IN LISTS DNG_LINEARIZE_AOT_INPUTS)
    string(REGEX REPLACE "=.*" "" _dng_linearize_short "${_dng_linearize_input}")
    foreach(_dng_linearize_layout IN LISTS DNG_LINEARIZE_AOT_LAYOUTS)
        list(APPEND DNG_LINEARIZE_AOT_NAMES dng_linearize_${_dng_linearize_short}_${_dng_linearize_layout})
    endforeach()
endforeach()

# GPU opcode families: one archive per plane count. `dng_opcode_<family>` is the
# 3-plane interleaved kernel, `dng_opcode_<family>_p1` the same generator with
# planes=1 (2-D buffers); the host picks by the chain image's plane count.
# The float-math families (rowcol gainmap vignette) also have `_r255` archives
# (pixel_range=255, widened 8-bit images): their store scale is the pixel range.
# Enumerated OUTSIDE the `if(NOT DNG_CROSS_BUILD)` block: the cross build links
# DNG_OPCODE_AOT_LIBS from DNG_PREBUILT_AOT_DIR, so the names must exist there too;
# the block below only adds the custom commands for these names.
# Float images (float Stage 1, every float Stage 2) run `_f32` archives (pixel=float32)
# of every family; a 32-bit integer Stage 1 runs `_u32` archives (pixel=uint32) of the
# families the SDK accepts it in (MapTable, TrimBounds; the float-buffer kinds throw).
set(DNG_OPCODE_PIXEL_RANGE_FAMILIES rowcol gainmap vignette)
set(DNG_OPCODE_UINT32_FAMILIES lut16 trim_copy)
set(DNG_OPCODE_AOT_ARCHIVES "")
set(DNG_OPCODE_AOT_LIBS "")
set(DNG_OPCODE_AOT_TARGETS "")
foreach(opcode_family lut16 rowcol gainmap vignette trim_copy)
    set(opcode_variant_suffixes "_f32")
    if(opcode_family IN_LIST DNG_OPCODE_PIXEL_RANGE_FAMILIES)
        list(APPEND opcode_variant_suffixes "_r255")
    endif()
    if(opcode_family IN_LIST DNG_OPCODE_UINT32_FAMILIES)
        list(APPEND opcode_variant_suffixes "_u32")
    endif()
    foreach(plane_suffix "" "_p1")
        foreach(variant_suffix "" ${opcode_variant_suffixes})
            set(opcode_archive dng_opcode_${opcode_family}${plane_suffix}${variant_suffix})
            set(opcode_generator_args "")
            if(NOT plane_suffix STREQUAL "")
                list(APPEND opcode_generator_args planes=1)
            endif()
            if(variant_suffix STREQUAL "_r255")
                list(APPEND opcode_generator_args pixel_range=255)
            elseif(variant_suffix STREQUAL "_f32")
                list(APPEND opcode_generator_args pixel=float32)
            elseif(variant_suffix STREQUAL "_u32")
                list(APPEND opcode_generator_args pixel=uint32)
            endif()
            list(APPEND DNG_OPCODE_AOT_ARCHIVES ${opcode_archive})
            set(DNG_OPCODE_AOT_FAMILY_${opcode_archive} ${opcode_family})
            set(DNG_OPCODE_AOT_GENERATOR_ARGS_${opcode_archive} ${opcode_generator_args})
            list(APPEND DNG_OPCODE_AOT_LIBS ${HALIDE_OUTPUT_DIR}/${opcode_archive}${DNG_AOT_LIB_EXT})
            list(APPEND DNG_OPCODE_AOT_TARGETS ${opcode_archive}_aot_target)
        endforeach()
    endforeach()
endforeach()

# float32 variants of the Stage-4 kernels (GeneratorParam pixel=float32): the
# same generator bodies read the float32 Stage 3 of a float or uint32 DNG
# (dng_render_stage4_expr.h, source_pixel). Archive name = the uint16 twin's
# name + _f32, built and linked in the twin's family. Enumerated OUTSIDE the
# `if(NOT DNG_CROSS_BUILD)` block for the same reason as the opcode families:
# the cross build links the twin family's list from DNG_PREBUILT_AOT_DIR.
if(DNG_STAGE4_SPLIT_KERNEL)
    set(DNG_STAGE4_F32_TWINS
        dng_render_stage4_split
        dng_render_stage4_split_yuv420
        dng_render_stage4_split_scaled
        dng_render_stage4_split_scaled_yuv420)
else()
    set(DNG_STAGE4_F32_TWINS
        dng_render_stage4
        dng_render_stage4_yuv420
        dng_render_stage4_scaled_preavg
        dng_render_stage4_scaled_preavg_yuv420)
endif()
set(DNG_STAGE4_F32_AOT_LIBS "")
set(DNG_STAGE4_F32_AOT_TARGETS "")
foreach(stage4_twin IN LISTS DNG_STAGE4_F32_TWINS)
    list(APPEND DNG_STAGE4_F32_AOT_LIBS ${HALIDE_OUTPUT_DIR}/${stage4_twin}_f32${DNG_AOT_LIB_EXT})
    list(APPEND DNG_STAGE4_F32_AOT_TARGETS ${stage4_twin}_f32_aot_target)
endforeach()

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

# W6 M-4: Standalone Halide runtime replaces legacy dng_pipeline.a runtime anchor.
# Any generator binary can emit the runtime via `-r`; we use dng_cfa_demosaic_generator.
# Emitted as an object (DNG_HALIDE_RUNTIME_OBJECT) for the runtime target
# without its Vulkan module; the `halide_runtime` library below adds the forked
# Vulkan module (native/halide_runtime_fork/README.md).
add_custom_command(
    OUTPUT ${DNG_HALIDE_RUNTIME_OBJECT}
    COMMAND dng_cfa_demosaic_generator -r halide_runtime -e object -o ${HALIDE_OUTPUT_DIR} target=${DNG_HALIDE_RUNTIME_AOT_TARGET}
    DEPENDS dng_cfa_demosaic_generator
    COMMENT "Generating standalone Halide runtime..."
)
add_custom_target(halide_runtime_target DEPENDS ${DNG_HALIDE_RUNTIME_OBJECT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${DNG_HALIDE_RUNTIME_OBJECT})

# The standalone warps, one generator for both SDK lens models (WarpRectilinear,
# WarpFisheye: lens=fisheye). One archive per lens, plane count (3 interleaved,
# 1 = the 2-D CFA mosaic of a warp in OpcodeList1/2) and pixel range (65535,
# 255 = a widened 8-bit image), plus the float-image archives (_f32):
# name|generator params.
set(DNG_EXACT_WARP_INSTANCES
    "rectilinear_warp|planes=3 pixel_range=65535"
    "rectilinear_warp_p1|planes=1 pixel_range=65535"
    "rectilinear_warp_r255|planes=3 pixel_range=255"
    "rectilinear_warp_p1_r255|planes=1 pixel_range=255"
    "rectilinear_warp_f32|planes=3 pixel=float32"
    "rectilinear_warp_p1_f32|planes=1 pixel=float32"
    "dng_warp_fisheye|lens=fisheye planes=3 pixel_range=65535"
    "dng_warp_fisheye_p1|lens=fisheye planes=1 pixel_range=65535"
    "dng_warp_fisheye_r255|lens=fisheye planes=3 pixel_range=255"
    "dng_warp_fisheye_p1_r255|lens=fisheye planes=1 pixel_range=255"
    "dng_warp_fisheye_f32|lens=fisheye planes=3 pixel=float32"
    "dng_warp_fisheye_p1_f32|lens=fisheye planes=1 pixel=float32")
set(DNG_EXACT_WARP_ARCHIVES)
foreach(warp_instance IN LISTS DNG_EXACT_WARP_INSTANCES)
    string(REPLACE "|" ";" warp_instance_fields "${warp_instance}")
    list(GET warp_instance_fields 0 warp_name)
    list(GET warp_instance_fields 1 warp_params)
    separate_arguments(warp_params UNIX_COMMAND "${warp_params}")
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/${warp_name}${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/${warp_name}.h
        COMMAND rectilinear_warp_generator -g rectilinear_warp -f ${warp_name} -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET} ${warp_params}
        DEPENDS rectilinear_warp_generator
        COMMENT "Generating Halide AOT ${warp_name}..."
    )
    list(APPEND DNG_EXACT_WARP_ARCHIVES ${HALIDE_OUTPUT_DIR}/${warp_name}${DNG_AOT_LIB_EXT})
endforeach()
add_custom_target(dng_warp_aot_target DEPENDS ${DNG_EXACT_WARP_ARCHIVES})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${DNG_EXACT_WARP_ARCHIVES})

# Table-driven Stage 3 demosaic of every rectangular CFA, uint16 and float32
# (pixel=float32) Stage 2; one generator body, archives differ only by params:
# period 0 = any pattern up to 8x8, period 2 = 2x2 patterns (table as 64
# kernel scalars).
set(DNG_CFA_DEMOSAIC_INSTANCES
    "dng_cfa_demosaic|period=0 table_scalars.size=0"
    "dng_cfa_demosaic_f32|period=0 table_scalars.size=0 pixel=float32"
    "dng_cfa_demosaic_period2|period=2 table_scalars.size=64"
    "dng_cfa_demosaic_period2_f32|period=2 table_scalars.size=64 pixel=float32")
set(DNG_CFA_DEMOSAIC_ARCHIVES)
foreach(cfa_demosaic_instance IN LISTS DNG_CFA_DEMOSAIC_INSTANCES)
    string(REPLACE "|" ";" cfa_demosaic_fields "${cfa_demosaic_instance}")
    list(GET cfa_demosaic_fields 0 cfa_demosaic_name)
    list(GET cfa_demosaic_fields 1 cfa_demosaic_params)
    separate_arguments(cfa_demosaic_params UNIX_COMMAND "${cfa_demosaic_params}")
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/${cfa_demosaic_name}${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/${cfa_demosaic_name}.h
        COMMAND dng_cfa_demosaic_generator -g dng_cfa_demosaic -f ${cfa_demosaic_name} -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET} slots=4 ${cfa_demosaic_params}
        DEPENDS dng_cfa_demosaic_generator
        COMMENT "Generating Halide AOT ${cfa_demosaic_name}..."
    )
    list(APPEND DNG_CFA_DEMOSAIC_ARCHIVES ${HALIDE_OUTPUT_DIR}/${cfa_demosaic_name}${DNG_AOT_LIB_EXT})
endforeach()
add_custom_target(dng_cfa_demosaic_aot_target DEPENDS ${DNG_CFA_DEMOSAIC_ARCHIVES})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${DNG_CFA_DEMOSAIC_ARCHIVES})

# Generic-RAW fused normalize + Bayer demosaic AOT kernel.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic.h
    COMMAND raw_bayer_demosaic_generator -g raw_bayer_demosaic -f raw_bayer_demosaic
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_bayer_demosaic_generator
    COMMENT "Generating Halide AOT generic Bayer normalize+demosaic..."
)
add_custom_target(raw_bayer_demosaic_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT})

# Fused Bayer demosaic + Stage-4 render AOT kernel. Uses
# GPU_STRICT_FLOAT_AOT_TARGET (not AOT_TARGET) because the fused kernel
# emits the final RGBA8 and must match Stage-4's strict_float form.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render.h
    COMMAND raw_bayer_fused_render_generator -g raw_bayer_fused_render -f raw_bayer_fused_render
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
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
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420.h
    COMMAND raw_bayer_fused_render_generator -g raw_bayer_fused_render_yuv420 -f raw_bayer_fused_render_yuv420
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_bayer_fused_render_generator
    COMMENT "Generating Halide AOT fused Bayer demosaic+render (yuv420 planes)..."
)
add_custom_target(raw_bayer_fused_render_yuv420_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT})

# The DNG members of the same family (RawBayerFusedRenderGenerator.cpp,
# ExactWarpDemosaicFrameSource): demosaic frame + the exact WarpRectilinear
# evaluated inside the colour kernel, rgba8 and yuv420, so the Bayer unscaled
# DNG route allocates no Stage-3 RGB16 region. Same generator binary, same
# GPU_STRICT_FLOAT_AOT_TARGET as dng_demosaic_warp and the colour kernels,
# unconditional on every backend.
foreach(dng_bayer_warp_fused_entry dng_bayer_warp_fused_render dng_bayer_warp_fused_render_yuv420)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_entry}${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_entry}.h
        COMMAND raw_bayer_fused_render_generator -g ${dng_bayer_warp_fused_entry} -f ${dng_bayer_warp_fused_entry}
                -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS raw_bayer_fused_render_generator
        COMMENT "Generating Halide AOT ${dng_bayer_warp_fused_entry} (demosaic frame + exact warp + render)..."
    )
    add_custom_target(${dng_bayer_warp_fused_entry}_aot_target
        DEPENDS ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_entry}${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_entry}${DNG_AOT_LIB_EXT})
    # Float Stage 2 (float and uint32 DNGs): the same generator with
    # pixel=float32 (ExactWarpDemosaicFrameSource), name + _f32.
    set(dng_bayer_warp_fused_f32 ${dng_bayer_warp_fused_entry}_f32)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_f32}${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_f32}.h
        COMMAND raw_bayer_fused_render_generator -g ${dng_bayer_warp_fused_entry} -f ${dng_bayer_warp_fused_f32}
                -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET} pixel=float32
        DEPENDS raw_bayer_fused_render_generator
        COMMENT "Generating Halide AOT ${dng_bayer_warp_fused_f32} (float32 Stage 2)..."
    )
    add_custom_target(${dng_bayer_warp_fused_f32}_aot_target
        DEPENDS ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_f32}${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/${dng_bayer_warp_fused_f32}${DNG_AOT_LIB_EXT})
endforeach()

# X-Trans fusion (2026-10-02): fused X-Trans demosaic + Stage-4 render, rgba8
# and yuv420 entries from ONE generator binary. GPU_STRICT_FLOAT_AOT_TARGET
# (not AOT_TARGET) for the same reason as the Bayer pair above: it emits the
# final output and must match Stage-4's strict_float form.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render.h
    COMMAND raw_xtrans_fused_render_generator -g raw_xtrans_fused_render -f raw_xtrans_fused_render
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_xtrans_fused_render_generator
    COMMENT "Generating Halide AOT fused X-Trans demosaic+render..."
)
add_custom_target(raw_xtrans_fused_render_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420.h
    COMMAND raw_xtrans_fused_render_generator -g raw_xtrans_fused_render_yuv420 -f raw_xtrans_fused_render_yuv420
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_xtrans_fused_render_generator
    COMMENT "Generating Halide AOT fused X-Trans demosaic+render (yuv420 planes)..."
)
add_custom_target(raw_xtrans_fused_render_yuv420_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT})

# Foveon fusion (2026-10-02): fused X3F linear-RGB normalize + Stage-4 render.
# GPU_STRICT_FLOAT_AOT_TARGET for the same reason as the Bayer-fused kernel:
# it emits the final pixels and must match Stage-4's strict_float form.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render.h
    COMMAND raw_linear_rgb_fused_render_generator -g raw_linear_rgb_fused_render -f raw_linear_rgb_fused_render
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_linear_rgb_fused_render_generator
    COMMENT "Generating Halide AOT fused linear-RGB (X3F) normalize+render..."
)
add_custom_target(raw_linear_rgb_fused_render_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420.h
    COMMAND raw_linear_rgb_fused_render_generator -g raw_linear_rgb_fused_render_yuv420 -f raw_linear_rgb_fused_render_yuv420
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_linear_rgb_fused_render_generator
    COMMENT "Generating Halide AOT fused linear-RGB (X3F) normalize+render (yuv420 planes)..."
)
add_custom_target(raw_linear_rgb_fused_render_yuv420_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT})

# Device-side zero fill of the yuv420 plane gaps (dng_render_halide.cpp
# Stage4Destination::fill_plane_gaps). Every yuv420 destination runs it, on
# both Stage-4 families, so it rides the family list below.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/ceyx_device_zero_fill${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/ceyx_device_zero_fill.h
    COMMAND dng_render_generator -g ceyx_device_zero_fill -f ceyx_device_zero_fill
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS dng_render_generator
    COMMENT "Generating Halide AOT device zero fill..."
)
add_custom_target(ceyx_device_zero_fill_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/ceyx_device_zero_fill${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/ceyx_device_zero_fill${DNG_AOT_LIB_EXT})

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
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render_yuv420_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/ceyx_device_zero_fill${DNG_AOT_LIB_EXT})
set(DNG_FUSED_BAYER_AOT_TARGETS
    raw_bayer_fused_render_aot_target
    raw_bayer_fused_render_yuv420_aot_target
    raw_xtrans_fused_render_aot_target
    raw_xtrans_fused_render_yuv420_aot_target
    raw_linear_rgb_fused_render_aot_target
    raw_linear_rgb_fused_render_yuv420_aot_target
    dng_bayer_warp_fused_render_aot_target
    dng_bayer_warp_fused_render_yuv420_aot_target
    dng_bayer_warp_fused_render_f32_aot_target
    dng_bayer_warp_fused_render_yuv420_f32_aot_target
    ceyx_device_zero_fill_aot_target)

# Generic-RAW fused normalize + X-Trans demosaic AOT kernel.
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic.h
    COMMAND raw_xtrans_demosaic_generator -g raw_xtrans_demosaic -f raw_xtrans_demosaic
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_xtrans_demosaic_generator
    COMMENT "Generating Halide AOT generic X-Trans normalize+demosaic..."
)
add_custom_target(raw_xtrans_demosaic_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT})

# Generic-RAW linear-RGB normalize-only AOT kernel (no demosaic).
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize.h
    COMMAND raw_linear_rgb_normalize_generator -g raw_linear_rgb_normalize -f raw_linear_rgb_normalize
            -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS raw_linear_rgb_normalize_generator
    COMMENT "Generating Halide AOT generic linear-RGB normalize..."
)
add_custom_target(raw_linear_rgb_normalize_aot_target
    DEPENDS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp.h
    COMMAND dng_demosaic_warp_generator -g dng_demosaic_warp -f dng_demosaic_warp -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS dng_demosaic_warp_generator
    COMMENT "Generating Halide AOT Stage3 Demosaic+Warp..."
)
add_custom_target(dng_demosaic_warp_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT})
add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp_f32${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp_f32.h
    COMMAND dng_demosaic_warp_generator -g dng_demosaic_warp -f dng_demosaic_warp_f32 -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET} pixel=float32
    DEPENDS dng_demosaic_warp_generator
    COMMENT "Generating Halide AOT Stage3 Demosaic+Warp (float32)..."
)
add_custom_target(dng_demosaic_warp_f32_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp_f32${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp_f32${DNG_AOT_LIB_EXT})

# The fused Stage-4 kernel and its yuv420 sibling serve the non-split (Metal)
# family only; Vulkan routes to the split kernels and never calls them.
if(NOT DNG_STAGE4_SPLIT_KERNEL)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4.h
        COMMAND dng_render_generator -g dng_render_stage4 -f dng_render_stage4 -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render..."
    )
    add_custom_target(dng_render_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT})
endif()

# Sized decode (targetWidth): the box-filter-downscaling Stage4 variant that
# averages the Stage3 source BEFORE the colour math. Emitted from the SAME
# generator binary via -g/-f, so dng_render_stage4 itself stays byte-identical
# (its output SHAs are pinned gate artifacts).
if(NOT DNG_STAGE4_SPLIT_KERNEL)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg.h
        COMMAND dng_render_generator -g dng_render_stage4_scaled_preavg -f dng_render_stage4_scaled_preavg -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (box-filter scaled, pre-average)..."
    )
    add_custom_target(dng_render_scaled_preavg_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT})
endif()

# The yuv420 output variant of the pre-average SCALED kernel —
# the missing cross of the geometry axis (above) with the format axis (below).
# Halcyon requests yuv420 at max_dim=2800, so every RAW larger than that is a
# scaled yuv420 request; without this archive the host had to refuse them all
# (kRawErrKernelFailed / -208). Emitted from the SAME generator binary via
# -g/-f, exactly like every variant around it, so dng_render_stage4 itself stays
# byte-identical (its output SHAs are pinned gate artifacts).
if(NOT DNG_STAGE4_SPLIT_KERNEL)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420.h
        COMMAND dng_render_generator -g dng_render_stage4_scaled_preavg_yuv420 -f dng_render_stage4_scaled_preavg_yuv420 -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (box-filter scaled, pre-average, yuv420 planes)..."
    )
    add_custom_target(dng_render_scaled_preavg_yuv420_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT})
endif()

# The yuv420 output variant of the non-split Stage-4 kernel
# (Metal family). Emitted from the SAME generator binary via -g/-f,
# exactly like the scaled variants above, so dng_render_stage4 itself stays
# byte-identical (its output SHAs are pinned gate artifacts).
# The format is decided by which entry the host calls — never by a kernel branch.
if(NOT DNG_STAGE4_SPLIT_KERNEL)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420.h
        COMMAND dng_render_generator -g dng_render_stage4_yuv420 -f dng_render_stage4_yuv420 -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (yuv420 planes)..."
    )
    add_custom_target(dng_render_yuv420_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT})
endif()

# Vulkan three-channel-split Stage4 generator (was Android-only; see
# the DNG_STAGE4_SPLIT_KERNEL note above).
# Eliminates Tuple + dim(2) codegen that triggers the Halide SPIR-V R==G bug (found on v21, not re-tested on v22.1.0).
if(DNG_STAGE4_SPLIT_KERNEL)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split.h
        COMMAND dng_render_generator -g dng_render_stage4_split -f dng_render_stage4_split -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (Android 3-channel split)..."
    )
    add_custom_target(dng_render_android_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split${DNG_AOT_LIB_EXT})

    # The yuv420 output variant of the split Stage-4 kernel
    # (Vulkan family). Same colour header and the SAME plane-write
    # helper as the non-split variant above; the two differ only in where the
    # RGB comes from, which is the whole point of the shared helper.
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_yuv420.h
        COMMAND dng_render_generator -g dng_render_stage4_split_yuv420 -f dng_render_stage4_split_yuv420 -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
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
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled.h
        COMMAND dng_render_generator -g dng_render_stage4_split_scaled -f dng_render_stage4_split_scaled -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (3-channel split, box-filter scaled)..."
    )
    add_custom_target(dng_render_split_scaled_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled${DNG_AOT_LIB_EXT})

    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420.h
        COMMAND dng_render_generator -g dng_render_stage4_split_scaled_yuv420 -f dng_render_stage4_split_scaled_yuv420 -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET}
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT Stage4 Render (3-channel split, box-filter scaled, yuv420 planes)..."
    )
    add_custom_target(dng_render_split_scaled_yuv420_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_render_stage4_split_scaled_yuv420${DNG_AOT_LIB_EXT})
endif()

# float32 variants of the Stage-4 kernels: enumerated above the block
# (DNG_STAGE4_F32_TWINS).
foreach(stage4_twin IN LISTS DNG_STAGE4_F32_TWINS)
    set(stage4_f32 ${stage4_twin}_f32)
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/${stage4_f32}${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/${stage4_f32}.h
        COMMAND dng_render_generator -g ${stage4_twin} -f ${stage4_f32} -o ${HALIDE_OUTPUT_DIR} target=${GPU_STRICT_FLOAT_AOT_TARGET} pixel=float32
        DEPENDS dng_render_generator
        COMMENT "Generating Halide AOT ${stage4_f32} (float32 Stage 3)..."
    )
    add_custom_target(${stage4_f32}_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/${stage4_f32}${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/${stage4_f32}${DNG_AOT_LIB_EXT})
endforeach()

# GPU opcode family archives: enumerated above the block (DNG_OPCODE_AOT_ARCHIVES).
foreach(opcode_archive IN LISTS DNG_OPCODE_AOT_ARCHIVES)
    set(opcode_family ${DNG_OPCODE_AOT_FAMILY_${opcode_archive}})
    add_custom_command(
        OUTPUT ${HALIDE_OUTPUT_DIR}/${opcode_archive}${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/${opcode_archive}.h
        COMMAND dng_opcode_${opcode_family}_generator -g dng_opcode_${opcode_family}
            -f ${opcode_archive} -o ${HALIDE_OUTPUT_DIR}
            target=${GPU_STRICT_FLOAT_AOT_TARGET} ${DNG_OPCODE_AOT_GENERATOR_ARGS_${opcode_archive}}
        DEPENDS dng_opcode_${opcode_family}_generator
        COMMENT "Generating Halide AOT GPU opcode family ${opcode_archive}..."
    )
    add_custom_target(${opcode_archive}_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/${opcode_archive}${DNG_AOT_LIB_EXT})
    list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/${opcode_archive}${DNG_AOT_LIB_EXT})
endforeach()

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_constant${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_constant.h
    COMMAND dng_opcode_bad_pixels_constant_generator -g dng_opcode_bad_pixels_constant -f dng_opcode_bad_pixels_constant -o ${HALIDE_OUTPUT_DIR}
        target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS dng_opcode_bad_pixels_constant_generator
    COMMENT "Generating Halide AOT GPU opcode family dng_opcode_bad_pixels_constant..."
)
add_custom_target(dng_opcode_bad_pixels_constant_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_constant${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_constant${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_points${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_points.h
    COMMAND dng_opcode_bad_pixels_list_generator -g dng_opcode_bad_pixels_list_points -f dng_opcode_bad_pixels_list_points -o ${HALIDE_OUTPUT_DIR}
        target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS dng_opcode_bad_pixels_list_generator
    COMMENT "Generating Halide AOT GPU opcode family dng_opcode_bad_pixels_list_points..."
)
add_custom_target(dng_opcode_bad_pixels_list_points_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_points${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_points${DNG_AOT_LIB_EXT})

add_custom_command(
    OUTPUT ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_rects${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_rects.h
    COMMAND dng_opcode_bad_pixels_list_generator -g dng_opcode_bad_pixels_list_rects -f dng_opcode_bad_pixels_list_rects -o ${HALIDE_OUTPUT_DIR}
        target=${GPU_STRICT_FLOAT_AOT_TARGET}
    DEPENDS dng_opcode_bad_pixels_list_generator
    COMMENT "Generating Halide AOT GPU opcode family dng_opcode_bad_pixels_list_rects..."
)
add_custom_target(dng_opcode_bad_pixels_list_rects_aot_target DEPENDS ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_rects${DNG_AOT_LIB_EXT})
list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_rects${DNG_AOT_LIB_EXT})

# Stage 2 linearize, six archives from one generator. All six use the
# strict_float target (GPU_STRICT_FLOAT_AOT_TARGET = AOT_TARGET + strict_float):
# the uint32/float32 variants repeat the SDK's real32 order (memory.md Gotcha
# 119; Vulkan NoContraction comes from the runtime fork); the uint16 variants
# are integer-only, so the feature changes nothing there.
foreach(_dng_linearize_input IN LISTS DNG_LINEARIZE_AOT_INPUTS)
    string(REGEX REPLACE "=.*" "" _dng_linearize_short "${_dng_linearize_input}")
    string(REGEX REPLACE ".*=" "" _dng_linearize_type "${_dng_linearize_input}")
    foreach(_dng_linearize_layout IN LISTS DNG_LINEARIZE_AOT_LAYOUTS)
        set(_dng_linearize_name dng_linearize_${_dng_linearize_short}_${_dng_linearize_layout})
        add_custom_command(
            OUTPUT ${HALIDE_OUTPUT_DIR}/${_dng_linearize_name}${DNG_AOT_LIB_EXT} ${HALIDE_OUTPUT_DIR}/${_dng_linearize_name}.h
            COMMAND dng_linearize_generator -g dng_linearize -f ${_dng_linearize_name} -o ${HALIDE_OUTPUT_DIR}
                target=${GPU_STRICT_FLOAT_AOT_TARGET}
                input_type=${_dng_linearize_type} layout=${_dng_linearize_layout}
            DEPENDS dng_linearize_generator
            COMMENT "Generating Halide AOT Stage2 linearize ${_dng_linearize_name}..."
        )
        add_custom_target(${_dng_linearize_name}_aot_target
            DEPENDS ${HALIDE_OUTPUT_DIR}/${_dng_linearize_name}${DNG_AOT_LIB_EXT})
        list(APPEND DNG_AOT_DECLARED_OUTPUTS ${HALIDE_OUTPUT_DIR}/${_dng_linearize_name}${DNG_AOT_LIB_EXT})
    endforeach()
endforeach()

# When building host generators only (Stage 1), pull AOT targets into ALL
# so `cmake --build` actually runs the generators.
if(DNG_HOST_GENERATORS_ONLY)
    # Complete by construction: this is exactly the set of AOT archives this
    # configure declared, so stage 1 cannot omit something stage 2 links.
    add_custom_target(dng_all_aot ALL DEPENDS ${DNG_AOT_DECLARED_OUTPUTS})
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
        add_dependencies(halide_runtime halide_runtime_target)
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
        # The upstream loader lookup (upstream/vulkan_interface.h) picks the
        # loader file name by the runtime's WINDOWS define: without it a
        # Windows build looks for libvulkan.so.1 and never finds a GPU.
        if(WIN32)
            target_compile_definitions(halide_runtime PRIVATE WINDOWS)
        endif()
        # Consumers call the fork's pipeline-cache entries only on this backend.
        target_compile_definitions(halide_runtime INTERFACE CEYX_HALIDE_VULKAN_BACKEND=1)
        if(MSVC)
            target_compile_options(halide_runtime PRIVATE /clang:-ffreestanding /GR-)
        else()
            target_compile_options(halide_runtime PRIVATE -ffreestanding -fno-exceptions -fno-rtti)
        endif()
    endif()
    # Background compile of the GPU pipelines this device used before
    # (src/pipeline/gpu_pipeline_precompile.h), on every backend. A static
    # library that travels with the runtime: an image links its member exactly
    # where it links the runtime code that calls it, so an executable that
    # takes the runtime from the shared library also takes the shared
    # library's scheduler and never runs a second one (an INTERFACE source
    # would compile a copy into every such executable). Excluded from
    # NATIVE_SOURCES (cmake/pipeline.cmake). The pipelines come from the
    # generated registrations linked next to each archive (end of file).
    add_library(gpu_pipeline_precompile STATIC ${SRC_DIR}/pipeline/gpu_pipeline_precompile.cpp)
    target_include_directories(gpu_pipeline_precompile PRIVATE ${INC_DIR} ${HALIDE_DIR}/include)
    set_target_properties(gpu_pipeline_precompile PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(halide_runtime INTERFACE gpu_pipeline_precompile)
endif()

set(DNG_PIPELINE_AOT_LIBS
    halide_runtime
    ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_demosaic_warp_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_cfa_demosaic${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_cfa_demosaic_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_cfa_demosaic_period2${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_cfa_demosaic_period2_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/rectilinear_warp${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/rectilinear_warp_p1${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/rectilinear_warp_r255${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/rectilinear_warp_p1_r255${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/rectilinear_warp_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/rectilinear_warp_p1_f32${DNG_AOT_LIB_EXT}
    ${DNG_OPCODE_AOT_LIBS}
    ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_constant${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_points${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_opcode_bad_pixels_list_rects${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_warp_fisheye${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_warp_fisheye_p1${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_warp_fisheye_r255${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_warp_fisheye_p1_r255${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_warp_fisheye_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_warp_fisheye_p1_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_demosaic${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_bayer_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_xtrans_demosaic${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_normalize${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/raw_linear_rgb_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_bayer_warp_fused_render_yuv420_f32${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/ceyx_device_zero_fill${DNG_AOT_LIB_EXT})
set(DNG_PIPELINE_AOT_TARGETS
    halide_runtime_target
    dng_demosaic_warp_aot_target
    dng_demosaic_warp_f32_aot_target
    dng_cfa_demosaic_aot_target
    dng_warp_aot_target
    ${DNG_OPCODE_AOT_TARGETS}
    dng_opcode_bad_pixels_constant_aot_target
    dng_opcode_bad_pixels_list_points_aot_target
    dng_opcode_bad_pixels_list_rects_aot_target
    raw_bayer_demosaic_aot_target
    raw_bayer_fused_render_aot_target
    raw_bayer_fused_render_yuv420_aot_target
    raw_xtrans_fused_render_aot_target
    raw_xtrans_fused_render_yuv420_aot_target
    raw_xtrans_demosaic_aot_target
    raw_linear_rgb_normalize_aot_target
    raw_linear_rgb_fused_render_aot_target
    raw_linear_rgb_fused_render_yuv420_aot_target
    dng_bayer_warp_fused_render_aot_target
    dng_bayer_warp_fused_render_yuv420_aot_target
    dng_bayer_warp_fused_render_f32_aot_target
    dng_bayer_warp_fused_render_yuv420_f32_aot_target
    ceyx_device_zero_fill_aot_target)
# Stage 2 linearize archives (appended: link order is list order).
foreach(_dng_linearize_name IN LISTS DNG_LINEARIZE_AOT_NAMES)
    list(APPEND DNG_PIPELINE_AOT_LIBS ${HALIDE_OUTPUT_DIR}/${_dng_linearize_name}${DNG_AOT_LIB_EXT})
    list(APPEND DNG_PIPELINE_AOT_TARGETS ${_dng_linearize_name}_aot_target)
endforeach()
# Non-split Stage-4 family (macOS/Metal): the fused kernel, the pre-average
# scaled kernel and their yuv420 siblings, always linked together.
set(DNG_STAGE4_NONSPLIT_AOT_LIBS
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_yuv420${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg${DNG_AOT_LIB_EXT}
    ${HALIDE_OUTPUT_DIR}/dng_render_stage4_scaled_preavg_yuv420${DNG_AOT_LIB_EXT})
set(DNG_STAGE4_NONSPLIT_AOT_TARGETS
    dng_render_aot_target
    dng_render_yuv420_aot_target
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
# The float32 Stage-4 twins join their uint16 twins' family lists (link,
# Metal kernel table).
if(DNG_STAGE4_SPLIT_KERNEL)
    list(APPEND DNG_STAGE4_SPLIT_AOT_LIBS ${DNG_STAGE4_F32_AOT_LIBS})
    list(APPEND DNG_STAGE4_SPLIT_AOT_TARGETS ${DNG_STAGE4_F32_AOT_TARGETS})
else()
    list(APPEND DNG_STAGE4_NONSPLIT_AOT_LIBS ${DNG_STAGE4_F32_AOT_LIBS})
    list(APPEND DNG_STAGE4_NONSPLIT_AOT_TARGETS ${DNG_STAGE4_F32_AOT_TARGETS})
endif()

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

# =============================================================================
# Pipeline registrations for the background pipeline compile
# (src/pipeline/gpu_pipeline_precompile.h). Each archive's generated
# <name>.registration.cpp becomes an OBJECT library placed right after the
# archive in its *_LIBS list, so every image that links an archive through
# these lists registers that pipeline (halide_register_argv_and_metadata).
# Object files, not archive members: a member nothing references never loads.
# Placed after the Metal block, whose metallib table reads the archive paths.
# =============================================================================
if(NOT DNG_HOST_GENERATORS_ONLY)
    function(ceyx_add_pipeline_registrations libs_variable targets_variable)
        set(_libs_with_registrations)
        foreach(_lib IN LISTS ${libs_variable})
            list(APPEND _libs_with_registrations ${_lib})
            if(IS_ABSOLUTE "${_lib}")
                get_filename_component(_pipeline_name "${_lib}" NAME_WE)
                set(_registration_target ${_pipeline_name}_pipeline_registration)
                if(NOT TARGET ${_registration_target})
                    set(_registration_source ${HALIDE_OUTPUT_DIR}/${_pipeline_name}.registration.cpp)
                    set_source_files_properties(${_registration_source} PROPERTIES GENERATED TRUE)
                    # Built only for an image that links it: a family this
                    # backend does not generate (split vs non-split Stage 4)
                    # has no registration source.
                    add_library(${_registration_target} OBJECT EXCLUDE_FROM_ALL ${_registration_source})
                    # Linked into the shared library as well as executables.
                    set_target_properties(${_registration_target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
                    # The generation targets of this family, where this
                    # backend declares them (none in a cross build).
                    foreach(_generation_target IN LISTS ${targets_variable})
                        if(TARGET ${_generation_target})
                            add_dependencies(${_registration_target} ${_generation_target})
                        endif()
                    endforeach()
                endif()
                list(APPEND _libs_with_registrations ${_registration_target})
            endif()
        endforeach()
        set(${libs_variable} ${_libs_with_registrations} PARENT_SCOPE)
    endfunction()
    ceyx_add_pipeline_registrations(DNG_PIPELINE_AOT_LIBS DNG_PIPELINE_AOT_TARGETS)
    ceyx_add_pipeline_registrations(DNG_STAGE4_NONSPLIT_AOT_LIBS DNG_STAGE4_NONSPLIT_AOT_TARGETS)
    ceyx_add_pipeline_registrations(DNG_STAGE4_SPLIT_AOT_LIBS DNG_STAGE4_SPLIT_AOT_TARGETS)
    ceyx_add_pipeline_registrations(DNG_FUSED_BAYER_AOT_LIBS DNG_FUSED_BAYER_AOT_TARGETS)
endif()
