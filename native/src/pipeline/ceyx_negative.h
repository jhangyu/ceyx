// CeyxNegative: the SDK negative plus the Stage 2 build on the GPU
// (scratch/phase21-shared/seam.md section 1). Made by
// ConcurrentDngHost::Make_dng_negative; its only overrides are Parse (the
// WhiteLevel range rule) and DoBuildStage2 (the shared active-area clip), so
// every other SDK path (Stage 3, rendering) keeps the base behaviour.
#ifndef CEYX_NEGATIVE_H_
#define CEYX_NEGATIVE_H_

#include <chrono>
#include <cmath>
#include <cstdio>

#include <dng_auto_ptr.h>
#include <dng_exceptions.h>
#include <dng_host.h>
#include <dng_linearization_info.h>
#include <dng_negative.h>

#include "HalideRuntime.h"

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
  // OpcodeList1, the rule of dng_linearization_info::PostParse, and an active area
  // past the image is clipped to it), linearize,
  // linearization info cleared, OpcodeList2 then cleared. The negative keeps
  // no host Stage 2 image: `stage2.chain.current()` is the result. Returns
  // false with a stderr message at the first failing step; SDK exceptions
  // propagate.
  //
  // `stage1_upload_ms`, when not null, receives the time from the start of the
  // Stage 1 seed upload to a device sync right after it (the sync is made
  // only then).
  bool BuildStage2OnDevice(dng_host &host, DeviceStage2 &stage2,
                           double *stage1_upload_ms = nullptr) {
    if (!fStage1Image.Get()) {
      std::fprintf(stderr, "[Stage2Device] expected a Stage 1 image, got none\n");
      return false;
    }
    ClearRawImageDigest();
    ClearRawJPEGImage();
    ClearRawJPEGImageDigest();
    SetRawFloatBitDepth(0);
    const auto uploadStart = std::chrono::high_resolution_clock::now();
    if (!dng_stage2_seed_upload(*fStage1Image, stage2)) return false;
    if (stage1_upload_ms != nullptr) {
      const int syncReturnCode = halide_device_sync(nullptr, stage2.chain.current().buf);
      if (syncReturnCode != 0) {
        std::fprintf(stderr, "[Stage2Device] expected device sync rc=0 after the Stage 1 upload, got %d\n",
                     syncReturnCode);
        return false;
      }
      *stage1_upload_ms = std::chrono::duration<double, std::milli>(
                              std::chrono::high_resolution_clock::now() - uploadStart)
                              .count();
    }
    fStage1Image.Reset();
    if (!dng_opcode_gpu_apply_list(host, *this, fOpcodeList1, stage2.chain)) return false;
    fOpcodeList1.Clear();
    NeedLinearizationInfo();
    dng_linearization_info &info = *fLinearizationInfo.Get();
    const dng_rect image_bounds = stage2.chain.current().bounds;
    if (info.fActiveArea.IsEmpty()) info.fActiveArea = image_bounds;
    if (!ClipActiveAreaToImage(info, image_bounds)) return false;
    if (!dng_linearize_gpu_apply(host, info, stage2.chain)) return false;
    ClearLinearizationInfo();
    if (!dng_opcode_gpu_apply_list(host, *this, fOpcodeList2, stage2.chain)) return false;
    fOpcodeList2.Clear();
    return true;
  }

 protected:
  // The SDK parse, then the WhiteLevel range rule. Every negative of the
  // decode pipeline and of the differ's SDK reference side is made here, so
  // both reject the same files.
  void Parse(dng_host &host, dng_stream &stream, dng_info &info) override {
    dng_negative::Parse(host, stream, info);
    RequireWhiteLevelInLongRange(*fLinearizationInfo.Get());
  }

  // Lead decision 2026-11-22 (INVARIANTS.md): DNG 1.4 types WhiteLevel as SHORT
  // or LONG, but the SDK only warns on another type (dng_ifd.cpp CheckTagType)
  // and reads a DOUBLE as is. A WhiteLevel that is not finite or is above the
  // LONG range makes the float32 linearization scale NaN or 0, and the SDK's NaN
  // result then depends on the CPU and the compiler (x86 vs arm64). Such a file
  // is a bad format error after a message naming the range and the value.
  static constexpr real64 kMaximumWhiteLevel = 4294967295.0;  // 2^32 - 1, the LONG range
  static void RequireWhiteLevelInLongRange(const dng_linearization_info &info) {
    for (uint32 plane = 0; plane < kMaxSamplesPerPixel; ++plane) {
      const real64 white = info.fWhiteLevel[plane];
      if (std::isfinite(white) && white <= kMaximumWhiteLevel) continue;
      std::fprintf(stderr,
                   "[Parse] expected a finite WhiteLevel <= %.0f (DNG 1.4: SHORT or LONG), "
                   "got %.17g for plane %u\n",
                   kMaximumWhiteLevel, white, plane);
      ThrowBadFormat("WhiteLevel outside the LONG range");
    }
  }

  // User ruling 2026-11-22 (INVARIANTS.md): an active area past the image
  // OpcodeList1 leaves is clipped to the intersection (the SDK would read out
  // of bounds), so the linearization tables are built for the clipped area.
  // The one clip rule of the GPU path (BuildStage2OnDevice) and the SDK path
  // (DoBuildStage2 below). Returns false with a stderr message naming both
  // rectangles when the intersection is empty.
  static bool ClipActiveAreaToImage(dng_linearization_info &info, const dng_rect &image_bounds) {
    const dng_rect expected_active_area = info.fActiveArea;
    info.fActiveArea = expected_active_area & image_bounds;
    if (!info.fActiveArea.IsEmpty()) return true;
    std::fprintf(stderr,
                 "[Stage2] expected an active area that intersects the image after "
                 "OpcodeList1: active area t=%d l=%d b=%d r=%d, image bounds t=%d l=%d b=%d r=%d\n",
                 expected_active_area.t, expected_active_area.l, expected_active_area.b,
                 expected_active_area.r, image_bounds.t, image_bounds.l, image_bounds.b,
                 image_bounds.r);
    return false;
  }

  // The SDK Stage 2 build with the active area clipped first; an empty
  // intersection is a bad format error after the message above.
  void DoBuildStage2(dng_host &host) override {
    if (!ClipActiveAreaToImage(*fLinearizationInfo.Get(), fStage1Image->Bounds())) {
      ThrowBadFormat();
    }
    dng_negative::DoBuildStage2(host);
  }

  explicit CeyxNegative(dng_host &host) : dng_negative(host) {}
};

#endif  // CEYX_NEGATIVE_H_
