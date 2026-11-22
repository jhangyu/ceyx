#ifndef DNG_WARP_HALIDE_H_
#define DNG_WARP_HALIDE_H_

#include <cstdint>
#include <memory>
#include <vector>

class dng_negative;
class dng_opcode_WarpFisheye;
class dng_opcode_WarpRectilinear;
class dng_rect;

// The SDK warp model whose radial ratio the exact warp evaluates
// (dng_lens_correction.cpp: dng_warp_params_rectilinear::EvaluateRatio,
// dng_warp_params_fisheye::EvaluateRatio).
enum class WarpLensModel { kRectilinear, kFisheye };

struct WarpRectilinearParams {
    uint32_t planes = 0;
    double rad_params64[4][4] = {};
    double tan_params64[4][2] = {};
    double center_h64 = 0.5;
    double center_v64 = 0.5;
    double pixel_aspect_ratio64 = 1.0;
    bool is_rad_nop_all = false;
    bool is_tan_nop_all = false;
    // kFisheye (dng_warp_params_fisheye): rad_params64 hold its K0..K3,
    // tan_params64 stay 0, is_tan_nop_all is true, and the ratio is the
    // fisheye one (dng_warp_halide.cpp sdkSrcPixelPosition).
    WarpLensModel model = WarpLensModel::kRectilinear;
};

// False when the opcode cannot run as a warp exactly like the SDK: not valid
// for the negative (plane count other than 1 or its colour channels), or a
// no-op (the SDK skips a no-op opcode in AboutToApply). The caller then leaves
// the opcode to the opcode chain, whose AboutToApply gives the SDK's skip or
// error. A 3-plane image uses blocks 0..2; a one-plane image uses block 0 (the
// caller sets planes = 1).
bool extractWarpRectilinearParams(const dng_opcode_WarpRectilinear& opcode,
                                  const dng_negative& negative,
                                  WarpRectilinearParams& params);

// The exact warp parameters of a WarpFisheye the SDK's reader and AboutToApply
// accepted (fPlanes 1..kMaxColorPlanes; a fisheye is never a no-op).
WarpRectilinearParams warpFisheyeParams(const dng_opcode_WarpFisheye& opcode, const dng_negative& negative);

// No radial or tangential distortion. Drives the fused kernel at warmup.
WarpRectilinearParams identityWarpRectilinearParams();

// Word layout of the exact warp kernels' arguments, shared by the host
// (dng_warp_halide.cpp) and the generators (dng_halide_utils.h). Every real64
// is two uint32 words: high word (sign, exponent, top fraction bits), then low
// word. Every real32 is one word of float bits.
namespace ceyx_exact_warp {
constexpr int kChannels = 3;
// Per output channel: K0..K3, kt0, kt1, 2*kt0, 2*kt1 (real64).
constexpr int kPlaneDoubles = 8;
constexpr int kPlaneWords = 2 * kPlaneDoubles;
// center.h, center.v, fNormRadius, fPixelScaleVInv (real64).
constexpr int kGlobalDoubles = 4;
constexpr int kGlobalWords = 2 * kGlobalDoubles;
// The parameter buffer: kChannels plane blocks, then the globals, then the
// double-f32 fast path block (df32_fast_position.h). A double-f32 value is two
// real32 words: hi = (real32) d, lo = (real32) (d - hi).
constexpr int kGlobalWordOffset = kChannels * kPlaneWords;
// Fast path block: per channel K0..K3 (double-f32), then center.h, center.v
// (double-f32), then the in-bin fraction thresholds low and high (real32),
// the fast path switch (0 = every pixel runs the real64 path), and the
// subsample bins floor (32 * center.h), floor (32 * center.v) (int32; -1 when
// the center is outside [0, 2^20)): an axis with diff = 0 has sPos = center
// exactly.
constexpr int kFastWordOffset = kGlobalWordOffset + kGlobalWords;
constexpr int kFastPlaneWords = 8;
constexpr int kFastCenterWord = kFastWordOffset + kChannels * kFastPlaneWords;
constexpr int kFastLowWord = kFastCenterWord + 4;
constexpr int kFastHighWord = kFastLowWord + 1;
constexpr int kFastAllowedWord = kFastHighWord + 1;
constexpr int kFastCenterBinWord = kFastAllowedWord + 1;
// Per channel: 1 when its radial coefficients are (1, 0, 0, 0) (identity
// plane: the bins are the per-row and per-column identity bins below).
constexpr int kFastIdentityWord = kFastCenterBinWord + 2;
constexpr int kParamWords = kFastIdentityWord + kChannels;
// Per destination row: diff.v, diffNorm.v, diffNormScaled.v, diffNormSqr.v,
// 2 * diffNormSqr.v (real64), then the SDK clip tile row index (one int32
// word), then diff.v and diffNormSqr.v as double-f32, then the identity
// plane's bin of the row (int32, -1 when not usable).
constexpr int kRowDoubles = 5;
constexpr int kRowTileWord = 2 * kRowDoubles;
constexpr int kRowFastWord = kRowTileWord + 1;
constexpr int kRowIdentityBinWord = kRowFastWord + 4;
constexpr int kRowWords = kRowIdentityBinWord + 1;
// Per destination column: diff.h, diffNorm.h (= diffNormScaled.h),
// diffNormSqr.h, 2 * diffNormSqr.h (real64), then the SDK clip tile column index
// (one int32 word), then diff.h and diffNormSqr.h as double-f32, then the
// identity plane's bin of the column (int32, -1 when not usable).
constexpr int kColDoubles = 4;
constexpr int kColTileWord = 2 * kColDoubles;
constexpr int kColFastWord = kColTileWord + 1;
constexpr int kColIdentityBinWord = kColFastWord + 4;
constexpr int kColWords = kColIdentityBinWord + 1;
// SDK dng_filter_warp::GetSrcPixelPosition branches.
constexpr int kModeRadial = 0;      // fIsTanNOP
constexpr int kModeTangential = 1;  // fIsRadNOP
constexpr int kModeBoth = 2;
// dng_warp_params_fisheye::EvaluateRatio's threshold: rSqr below it gives ratio 1.
constexpr double kFisheyeRatioEpsilon = 1.0e-12;
// dng_resample_weights_2d of the bicubic kernel (dng_resample.cpp:372-392):
// the weight of phase (fract.v, fract.h), row i, column j is
// RN(RN(K[fract.h][j] * K[fract.v][i]) * S[fract.v * 32 + fract.h]) in real32,
// where K is the kernel tap (real32) Evaluate (tap + kTapOffset - fract / 32)
// and S the phase's scale (real32) (1.0 / total of the unscaled weights).
// The kernels compute K and S in closed form (no table):
// - K = N * 2^-kTapNumeratorShift with the integer N of
//   bicubicTapNumerator. At x = m / 32 every intermediate of the SDK's real64
//   Evaluate (A = -0.75) is exact and so is its (real32) cast; |N| <= 2^17,
//   so the int -> float conversion and the power-of-two scale are exact too,
//   under any float mode.
// - S is 1 - 2^-24 (kReducedScaleBits) on the 28 phases whose
//   bicubicScaleKey is one of kReducedScaleKeys, 1.0 on the other 996.
// The host compares both with the SDK's own table before the first warp
// (dng_warp_halide.cpp verifyBicubicWeightFormula; a mismatch aborts).
// Written once over the integer type: int32_t on the host, Halide::Expr in
// the kernels.
constexpr int kSubsamples = 32;
constexpr int kTaps = 4;
constexpr int kTapNumeratorShift = 17;
constexpr uint32_t kReducedScaleBits = 0x3F7FFFFFu;
constexpr int kReducedScaleKeys[] = {31, 49, 94, 198};

// 2^17 * Evaluate (x) of tap `tap` (0..3) at fraction `fraction` (0..31),
// from the distance m = 32 * |x|: taps 1 and 2 lie in |x| < 1, taps 0 and 3
// in 1 <= |x| <= 2 (both pieces are 0 at |x| = 1 and |x| = 2, like the SDK).
template <class Integer>
Integer bicubicTapNumerator(const Integer& fraction, int tap) {
    const Integer distance = tap == 0   ? kSubsamples + fraction
                             : tap == 1 ? fraction
                             : tap == 2 ? kSubsamples - fraction
                                        : 2 * kSubsamples - fraction;
    if (tap == 1 || tap == 2) {
        return (distance * 5 - 288) * distance * distance + 131072;
    }
    return ((distance * -3 + 480) * distance - 24576) * distance + 393216;
}

// The scale depends only on the folded fractions a = min(v, 32 - v) and
// b = min(h, 32 - h), symmetrically: key = 17 * min(a, b) + max(a, b).
template <class Integer, class Minimum>
Integer bicubicScaleKey(const Integer& fraction_v, const Integer& fraction_h, Minimum minimum) {
    const Integer folded_v = minimum(fraction_v, kSubsamples - fraction_v);
    const Integer folded_h = minimum(fraction_h, kSubsamples - fraction_h);
    const Integer smaller = minimum(folded_v, folded_h);
    return smaller * (kSubsamples / 2 + 1) + (folded_v + folded_h - smaller);
}

template <class Integer>
auto bicubicScaleIsReduced(const Integer& key) {
    return key == kReducedScaleKeys[0] || key == kReducedScaleKeys[1] || key == kReducedScaleKeys[2] ||
           key == kReducedScaleKeys[3];
}
// dng_resample_weights_2d::Offset() and Radius() of the bicubic kernel.
constexpr int kTapOffset = -1;
constexpr int kRadius = 2;
// The kernel packs ProcessArea's (sInt, sFct) of one axis into one int32:
// clamp (sInt, -kPackedWholeLimit, kPackedWholeLimit - 1) * kPackedFractionRange
// + sFct (sFct is in [0, 32] whenever |sPos| < 2^31). The clamp changes no
// output while the SDK bounds and every clip window bound stay within
// +-kPackedImageLimit (the host refuses the warp otherwise): a clamped tap is
// then outside its clip window on the same side as the unclamped one, so both
// are clipped to the same window edge with fraction 0.
constexpr int kPackedWholeLimit = 1 << 24;
constexpr int kPackedFractionRange = 64;
constexpr int kPackedImageLimit = 1 << 23;
}  // namespace ceyx_exact_warp

// Opaque handle forward-declaration needs the Halide C runtime type.
struct halide_buffer_t;

// Stage3 on the device. `warp` == nullptr runs the table-driven demosaic
// (dng_cfa_demosaic, period-2 archive for a 2x2 table) of the CFA `table`
// describes (dng_cfa_interpolation_table.h), Bayer included. A non-null
// `warp` (2x2 Bayer only) runs the fused demosaic + WarpRectilinear kernel,
// whose output equals the DNG SDK's WarpRectilinear Apply on the demosaiced
// image (SDK bounds origin 0). The output is an interleaved buffer of
// table->planes channels (3 or 4) of the mosaic's element type (uint16 or
// float32) that exists only on the device (host == nullptr), owned by the
// handle. `mosaic` is the 2-D uint16 or float32 Stage2 mosaic, current on the device (ceyx::DeviceSourceUpload); its extents give
// the width and height, and it must stay valid until the kernel has run (the
// caller keeps it for the handle's life). `table` must be non-null.
// `red_x` / `red_y` are the Bayer CFA phase (see dng_mosaic_halide.h), read
// only by the fused warp kernel (`warp` non-null, Bayer table); they must come from the file's CFAPattern tag.
// `arena` (the calling lane's, may be nullptr) holds a 3-channel output when
// `stage3_stays_on_device` (Stage4 reads the output on the device, no host
// step); otherwise Halide allocates it.
// Returns nullptr when the dispatch fails.
struct DngStage3DeviceHandle;
struct DngCfaInterpolationTable;
namespace ceyx {
class RawPersistentDeviceArena;
}
DngStage3DeviceHandle* dng_stage3_device_dispatch(const halide_buffer_t* mosaic,
                                                  const WarpRectilinearParams* warp,
                                                  const DngCfaInterpolationTable* table,
                                                  int red_x,
                                                  int red_y,
                                                  ceyx::RawPersistentDeviceArena* arena,
                                                  bool stage3_stays_on_device);

// The dispatch output: the device-resident Stage3 before OpcodeList3 (or
// after it, when the sole WarpRectilinear was fused). It seeds the GPU opcode
// chain (dng_opcode_gpu.h), whose warp step is dng_opcode_gpu_warp_rectilinear
// (dng_opcode_gpu_kinds.h, defined in dng_opcode_gpu_warp.cpp). Valid until
// dng_stage3_device_release.
halide_buffer_t* dng_stage3_device_buffer(DngStage3DeviceHandle* handle);

// Frees the handle and whatever device allocation it still owns. Null is a no-op.
void dng_stage3_device_release(DngStage3DeviceHandle* handle);

// --- The exact warp evaluated inside the Stage-4 colour kernel --------------
// (dng_bayer_warp_fused_render, RawBayerFusedRenderGenerator.cpp): the route
// for a Bayer negative whose OpcodeList3 is a sole WarpRectilinear, rendered
// unscaled from the device. No Stage-3 region exists; the colour kernel
// demosaics the mosaic into a frame and evaluates the warp per output pixel.

// Everything the exact warp kernels read besides the image (dng_warp_halide.cpp).
struct ExactWarpInputs;
namespace ceyx {
struct GpuRect;
struct GpuSegmentRequest;
}

// Builds the warp inputs for the 2-D uint16 or float32 device `mosaic` (the frame the
// colour kernel then reads; the caller keeps it); dispatches nothing, and the
// handle has no Stage-3 buffer (dng_stage3_device_buffer is an empty view
// on it). Returns nullptr on failure.
DngStage3DeviceHandle* dng_stage3_device_prepare_warp_render(const halide_buffer_t* mosaic,
                                                             const WarpRectilinearParams& warp);

// The warp inputs of a dng_stage3_device_prepare_warp_render handle.
ExactWarpInputs* dng_stage3_device_warp_inputs(DngStage3DeviceHandle* handle);

// Inclusive region of the demosaiced frame that the bicubic taps of the warp
// output rect `region` (Stage-3 coordinates) read: the whole frame when
// `region` is the whole frame, otherwise the clip-window union (the tap_*
// inputs of both exact warp kernels that read a demosaiced frame).
struct ExactWarpTapRegion {
    int32_t x_min = 0, x_max = 0, y_min = 0, y_max = 0;
};
ExactWarpTapRegion exactWarpTapRegion(const ExactWarpInputs& inputs, const ceyx::GpuRect& region);

// The same union for any output tile, the whole frame included (no
// whole-frame shortcut): the source rows a standalone warp kernel binds.
ExactWarpTapRegion exactWarpTileTapRegion(const ExactWarpInputs& inputs, const ceyx::GpuRect& tile);

// The kernel inputs for a warp of an image with SDK bounds `bounds`;
// nullptr when a bound or clip window is outside the packed tap range.
std::shared_ptr<ExactWarpInputs> buildExactWarpInputs(const dng_rect& bounds,
                                                      const WarpRectilinearParams& params);

// Appends the byte length of each device buffer buildExactWarpInputs binds for
// the same arguments (tile bounds, parameters, row terms, column terms), for
// device memory admission.
void exactWarpDeviceBufferSizes(const dng_rect& bounds, const WarpRectilinearParams& params,
                                std::vector<uint64_t>& sizes);

// The demosaiced frame a kernel materializes for `taps` (its align_bounds),
// and that frame's device bytes: 3 channels of the mosaic's element size
// (`mosaic_element_bytes`: 2 for uint16, 6 B/px; 4 for float32, 12 B/px).
ceyx::GpuRect exactWarpDemosaicFrame(const ExactWarpTapRegion& taps);
uint64_t exactWarpDemosaicFrameBytes(const ExactWarpTapRegion& taps, uint32_t mosaic_element_bytes);

// The warp arguments of every exact warp kernel, in their argument order.
struct ExactWarpKernelArguments {
    halide_buffer_t* params = nullptr;
    int32_t mode = 0;
    halide_buffer_t* row_terms = nullptr;
    halide_buffer_t* column_terms = nullptr;
    halide_buffer_t* tile_bounds = nullptr;
};
ExactWarpKernelArguments exactWarpKernelArguments(ExactWarpInputs& inputs);

// The fixed (unsegmented) bindings of every exact warp kernel.
void addExactWarpFixedBindings(ceyx::GpuSegmentRequest& request, ExactWarpInputs& inputs);

#endif  // DNG_WARP_HALIDE_H_
