// CeyxNegative: the SDK negative plus the Stage 2 build on the GPU
// (scratch/phase21-shared/seam.md section 1). Made by
// ConcurrentDngHost::Make_dng_negative; it overrides nothing, so every SDK
// path (BuildStage2Image, Stage 3, rendering) keeps the base behaviour.
#ifndef CEYX_NEGATIVE_H_
#define CEYX_NEGATIVE_H_

#include <cstdio>

#include <dng_auto_ptr.h>
#include <dng_exceptions.h>
#include <dng_host.h>
#include <dng_linearization_info.h>
#include <dng_negative.h>

#include "dng_linearize_gpu.h"
#include "dng_opcode_gpu.h"

class CeyxNegative : public dng_negative {
 public:
  // dng_negative::Make with this class (same new + Initialize).
  static dng_negative *Make(dng_host &host) {
    AutoPtr<CeyxNegative> result(new CeyxNegative(host));
    if (!result.Get()) ThrowMemoryFull();
    result->Initialize();
    return result.Release();
  }

  // The Stage 2 image on the device, in the SDK's BuildStage2Image order
  // (dng_negative.cpp) with no DNG save version set (Ceyx never sets one, so
  // the SDK's raw image stage is rawImageStageNone): the raw image digest,
  // JPEG and float bit depth cleared, upload of the raw Stage 1 (released on
  // the host right after), OpcodeList1 then cleared, linearization info
  // finalized (an empty active area becomes the image bounds after
  // OpcodeList1, the rule of dng_linearization_info::PostParse), linearize,
  // linearization info cleared, OpcodeList2 then cleared. The negative keeps
  // no host Stage 2 image: `stage2.chain.current()` is the result. Returns
  // false with a stderr message at the first failing step; SDK exceptions
  // propagate.
  bool BuildStage2OnDevice(dng_host &host, DeviceStage2 &stage2) {
    if (!fStage1Image.Get()) {
      std::fprintf(stderr, "[Stage2Device] expected a Stage 1 image, got none\n");
      return false;
    }
    ClearRawImageDigest();
    ClearRawJPEGImage();
    ClearRawJPEGImageDigest();
    SetRawFloatBitDepth(0);
    if (!dng_stage2_seed_upload(*fStage1Image, stage2)) return false;
    fStage1Image.Reset();
    if (!dng_opcode_gpu_apply_list(host, *this, fOpcodeList1, stage2.chain)) return false;
    fOpcodeList1.Clear();
    NeedLinearizationInfo();
    dng_linearization_info &info = *fLinearizationInfo.Get();
    if (info.fActiveArea.IsEmpty()) info.fActiveArea = stage2.chain.current().bounds;
    if (!dng_linearize_gpu_apply(host, info, stage2.chain)) return false;
    ClearLinearizationInfo();
    if (!dng_opcode_gpu_apply_list(host, *this, fOpcodeList2, stage2.chain)) return false;
    fOpcodeList2.Clear();
    return true;
  }

 protected:
  explicit CeyxNegative(dng_host &host) : dng_negative(host) {}
};

#endif  // CEYX_NEGATIVE_H_
