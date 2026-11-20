#ifndef RAW_RENDER_PARAMS_BUILDER_H_
#define RAW_RENDER_PARAMS_BUILDER_H_

// The LibRaw-side RenderParams builder. Fills the SAME
// RenderParams the DNG path fills, so both frontends feed one Stage4 core.
//
// No dng_negative and no LibRaw type appears in this interface: input is the
// plain-C contract.

#include "dng_render_params.h"
#include "raw_pipeline_contract.h"
#include "ceyx_ffi_export.h"

// Returns false when input.camera_to_pcs.valid == 0 (no invented matrix) or when develop.output_space is not sRGB.
CEYX_FFI_EXPORT bool raw_build_render_params(const RawGpuInput& input,
                              const RawDevelopParams& develop,
                              RenderParams& params);

#endif  // RAW_RENDER_PARAMS_BUILDER_H_
