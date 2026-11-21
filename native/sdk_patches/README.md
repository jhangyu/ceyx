# SDK Patches

Patches applied to `third_party/dng_sdk/source/` (the LIVE compiled vendor tree).

These diffs are maintained for traceability and to aid future SDK upgrades.

## Bridge-Related Patches

### 1. dng_opcode_list.cpp — Halide MapPolynomial hook (Stage 2)

**File**: `dng_opcode_list_cpp.patch`

Inserts two Halide GPU dispatch calls in `dng_opcode_list::Apply()`:
- `halide_try_dispatch_opcode2_batch()` — batched 3-plane MapPolynomial GPU dispatch
- `halide_try_dispatch_opcode2()` — single-op fallback

Both hook into the Stage2 OpcodeList2 Halide bridge (`dng_opcodelist2_halide.h`).
Also adds `#include "dng_opcodelist2_halide.h"` at the top.

### 2. dng_lens_correction.h — WarpParams accessor

**File**: `dng_lens_correction_h.patch`

Adds a public `WarpParams()` const accessor to `dng_opcode_WarpRectilinear`,
returning a const reference to the protected `fWarpParams` member. Required by
`dng_warp_halide.cpp` to extract warp polynomial coefficients for the Halide
Stage3 fused demosaic+warp kernel without friend access.

Discovered during the bridge source move (previously resolved implicitly
via the `dng_sdk_custom/source/` include path overlay).

### 3. dng_misc_opcodes.h / dng_lens_correction.h — GPU opcode accessors

**Files**: `dng_misc_opcodes_h.patch`, `dng_lens_correction_h_opcode_gpu.patch`

Read-only public accessors for the GPU opcode module
(`src/pipeline/dng_opcode_gpu.h`, design `OL3_GPU_DESIGN.md` 1.4): the
module reads every parameter the SDK computes from the opcode itself instead
of recomputing it. `dng_misc_opcodes.h`: `TrimRect` (TrimBounds);
`AreaSpec`, `Table16` (MapTable); `AreaSpec`, `Table32`, `TableScale`
(DeltaPerRow/Column); `AreaSpec`, `Table32` (ScalePerRow/Column).
`dng_lens_correction.h`: `WarpParams` (WarpFisheye); the state `Prepare`
computes for FixVignetteRadial (`SrcOriginH/V`, `SrcStepH/V`,
`TableInputBits`, `TableOutputBits`, `GainTable16`). No behaviour change.

### 4. dng_gain_map.h / dng_gain_map.cpp — GainMap segment export

**Files**: `dng_gain_map_h.patch`, `dng_gain_map_cpp.patch` (owned by the
GainMap family, design 3.3): runs the SDK's private interpolator to export the
per-row segment table the GPU GainMap kernel reads.

## Portability Patches

### 5. dng_file_stream.cpp — UTF-8 path open

**File**: `dng_file_stream_cpp.patch`

Replaces the constructor's `fopen` with `ceyx_fopen_utf8`
(`native/include/ceyx_utf8_path.h`). Paths reach the SDK as UTF-8 from the
FFI; on Windows plain `fopen` reads them in the ANSI code page, so a DNG under
any non-ASCII path (e.g. a Chinese folder name) failed to open. One line here
covers every `dng_file_stream` in the pipeline. No behaviour change off
Windows (`ceyx_fopen_utf8` is `fopen` there).

### 6. dng_lens_correction.cpp — vendored fdlibm atan

**File**: `dng_lens_correction_cpp_fdlibm_atan.patch`

`dng_warp_params_fisheye::Evaluate` (WarpFisheye) calls `ceyx_fdlibm_atan`
(`third_party/fdlibm/`, compiled into `dng_sdk` by `cmake/pipeline.cmake`)
instead of the platform libm `atan`. macOS libm and Android bionic differ by
1 ulp on part of the fisheye domain; one vendored function makes the SDK
reference identical on every platform, and the GPU WarpFisheye kernel
reproduces it bit for bit (`generators/sdk_f64_exact.h`).

### 7. dng_misc_opcodes.cpp — MapTable last-entry replication

**File**: `dng_misc_opcodes_cpp_maptable_last_entry.patch`

`dng_opcode_MapTable::ReplicateLastEntry` read `table[fCount]` (a slot nothing
wrote) as the value that fills every input above the table end, so those
outputs varied per process. Adobe DNG SDK 1.7.1 reads `table[fCount - 1]`
(the real last entry); this backports that line.

### 8. dng_linearization_info.h / .cpp — Stage 2 table accessor

**Files**: `dng_linearization_info_h.patch`, `dng_linearization_info_cpp.patch`

Moves the per-plane table build out of the `dng_linearize_plane` constructor
into the public `dng_linearization_info::BuildLinearizeTables(host,
srcPixelType, dstPixelType, plane, dng_linearize_tables &)`; the constructor
now calls it, so the CPU Stage 2 is unchanged (it stays the oracle). The new
`dng_linearize_tables` struct returns exactly what the SDK built: `fReal32`,
`fScale`, the 65536-entry scale/LUT table, the 2D and 1D black tables (int32,
or real32 for long/float sources). The GPU linearize kernel
(`DngLinearizeGenerator`, design `kernel-design.md` 5) reads these tables and
re-implements no real64 arithmetic.

## Local Changes Without a Patch File

Two Ceyx-local changes are compiled into the vendored tree but were never
exported as patches (commit fb5da44c, "Leica Q3 60 MP"). The vendored files
are the source of truth; no stock-SDK copy is kept to diff against.

### 9. dng_negative.cpp — in-place Stage 2

`DoBuildStage2` (~line 3760): a ttShort Stage 1 image whose bounds equal the
active area is linearized in place (`Linearize(stage1, stage1)`) and becomes
Stage 2, so no second full-size image is allocated. Pixel values are the same
as the allocating path (pointwise, read-then-write at the same position).

### 10. dng_linearization_info.cpp — constant-black collapse

In `BuildLinearizeTables` (~lines 418-470, formerly the end of the
`dng_linearize_plane` constructor): for byte/short sources with a short
destination, no 1D black table and a 2D table whose int32 entries are all
equal, the scale table is replaced by a uint16 table built with the integer
case's own arithmetic (`(scale + 128 - black) >> 8`, `Pin_uint16`) and the
2D table is dropped; Process then uses the simple LUT path. Same output
values, one table read per pixel.

## Applying

The build does not apply these files: `cmake/pipeline.cmake` compiles the
vendored tree directly, which already contains every change (patch files 1-8
are traceability only).

From the `native/` directory:

    git apply sdk_patches/dng_lens_correction_h.patch
    git apply sdk_patches/dng_opcode_list_cpp.patch
    git apply sdk_patches/dng_file_stream_cpp.patch
    git apply sdk_patches/dng_misc_opcodes_h.patch
    git apply sdk_patches/dng_lens_correction_h_opcode_gpu.patch
    git apply sdk_patches/dng_lens_correction_cpp_fdlibm_atan.patch
    git apply sdk_patches/dng_misc_opcodes_cpp_maptable_last_entry.patch
    git apply sdk_patches/dng_linearization_info_h.patch
    git apply sdk_patches/dng_linearization_info_cpp.patch

## Maintenance

- When upgrading the Adobe DNG SDK, replay these patches and re-run the
  decode matrix (`run_decode_matrix.py --repeat 3`) before trusting results.
