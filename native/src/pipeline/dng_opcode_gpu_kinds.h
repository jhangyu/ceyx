// Family entry points of the GPU opcode module (dng_opcode_gpu.h). One
// function per kernel family, one family per source file, so each family is
// owned by one implementer (OL3_GPU_DESIGN.md section 7). Each applies one SDK
// opcode of its kinds to the chain's current image, or returns false with a
// stderr message. `opcode` has passed AboutToApply.
#ifndef DNG_OPCODE_GPU_KINDS_H_
#define DNG_OPCODE_GPU_KINDS_H_

class dng_host;
class dng_negative;
class dng_opcode;
class DngDeviceOpcodeChain;

// MapTable, MapPolynomial (dng_opcode_gpu_lut.cpp).
bool dng_opcode_gpu_lut(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                        DngDeviceOpcodeChain &chain);
// DeltaPerRow, DeltaPerColumn, ScalePerRow, ScalePerColumn (dng_opcode_gpu_rowcol.cpp).
bool dng_opcode_gpu_rowcol(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                           DngDeviceOpcodeChain &chain);
// GainMap (dng_opcode_gpu_gainmap.cpp).
bool dng_opcode_gpu_gainmap(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                            DngDeviceOpcodeChain &chain);
// FixVignetteRadial (dng_opcode_gpu_vignette.cpp).
bool dng_opcode_gpu_vignette(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                             DngDeviceOpcodeChain &chain);
// FixBadPixelsConstant (dng_opcode_gpu_badpixels_constant.cpp); single-plane
// images, any opcode list; writes a new chain buffer.
bool dng_opcode_gpu_fix_bad_pixels_constant(dng_host &host, dng_negative &negative,
                                            dng_opcode &opcode, DngDeviceOpcodeChain &chain);
// FixBadPixelsList (dng_opcode_gpu_badpixels_list.cpp); single-plane images,
// any opcode list; writes a new chain buffer.
bool dng_opcode_gpu_fix_bad_pixels_list(dng_host &host, dng_negative &negative,
                                        dng_opcode &opcode, DngDeviceOpcodeChain &chain);
// TrimBounds (dng_opcode_gpu_trim.cpp).
bool dng_opcode_gpu_trim(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                         DngDeviceOpcodeChain &chain);
// WarpRectilinear, WarpFisheye (dng_opcode_gpu_warp.cpp).
bool dng_opcode_gpu_warp_rectilinear(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                                     DngDeviceOpcodeChain &chain);
bool dng_opcode_gpu_warp_fisheye(dng_host &host, dng_negative &negative, dng_opcode &opcode,
                                 DngDeviceOpcodeChain &chain);

#endif  // DNG_OPCODE_GPU_KINDS_H_
