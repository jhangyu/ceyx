#include "dng_opcode_gpu_pixel_range.h"

#include <cstdio>
#include <cstring>
#include <vector>

#include <dng_bottlenecks.h>
#include <dng_types.h>

namespace {

const uint32_t *buildTable(uint32_t pixel_range) {
  auto *table = new uint32_t[kOpcodeConversionEntries];  // leaked on purpose: immutable, process lifetime
  std::vector<uint16_t> all(kOpcodeConversionEntries);
  std::vector<real32> read(kOpcodeConversionEntries);
  for (uint32_t u = 0; u < kOpcodeConversionEntries; ++u) all[u] = static_cast<uint16_t>(u);
  DoCopyArea16_R32(all.data(), read.data(), 1, kOpcodeConversionEntries, 1, kOpcodeConversionEntries,
                   1, 1, kOpcodeConversionEntries, 1, 1, pixel_range);
  std::memcpy(table, read.data(), kOpcodeConversionEntries * sizeof(uint32_t));
  return table;
}

}  // namespace

const uint32_t *dng_opcode_gpu_u16_to_f32(uint32_t pixel_range) {
  static const uint32_t *const table16 = buildTable(kOpcodePixelRange16);
  static const uint32_t *const table8 = buildTable(kOpcodePixelRange8);
  if (pixel_range == kOpcodePixelRange16) return table16;
  if (pixel_range == kOpcodePixelRange8) return table8;
  return nullptr;
}

bool dng_opcode_gpu_planes_supported(const char *opcode_name, uint32_t planes) {
  if (planes == kOpcodeMosaicPlanes || planes == kOpcodeRgbPlanes) return true;
  std::fprintf(stderr, "[OpcodeGpu] %s needs a %u- or %u-plane image, got %u planes\n", opcode_name,
               kOpcodeMosaicPlanes, kOpcodeRgbPlanes, planes);
  return false;
}

const uint32_t *dng_opcode_gpu_u16_to_f32_checked(const char *opcode_name, uint32_t pixel_range) {
  const uint32_t *const table = dng_opcode_gpu_u16_to_f32(pixel_range);
  if (table == nullptr) {
    std::fprintf(stderr, "[OpcodeGpu] %s needs pixel range %u or %u, got %u\n", opcode_name,
                 kOpcodePixelRange8, kOpcodePixelRange16, pixel_range);
  }
  return table;
}
