// MapTable and MapPolynomial on the GPU opcode chain (OL3_GPU_DESIGN.md 3.4, 3.5;
// kernel generators/DngOpcodeLut16Generator.cpp).
#include <dng_opcodes.h>

#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_kinds.h"

bool dng_opcode_gpu_lut(dng_host &, dng_negative &, dng_opcode &opcode, DngDeviceOpcodeChain &) {
  return dng_opcode_gpu_unimplemented(opcode);
}
