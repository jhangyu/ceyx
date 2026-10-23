// gpu_transfer_counters.cpp — interface stub. The counting body lands with the
// gate unit that owns this file.

#include "gpu_transfer_counters.h"

namespace ceyx {

void gpu_transfer_note(GpuTransferKind, uint64_t) {}

}  // namespace ceyx

extern "C" CEYX_FFI_EXPORT int32_t ceyx_debug_gpu_transfer_counters(uint64_t bytes_out[4],
                                                                    uint64_t counts_out[4]) {
  for (int index = 0; index < 4; ++index) {
    bytes_out[index] = 0;
    counts_out[index] = 0;
  }
  return 0;
}

extern "C" CEYX_FFI_EXPORT void ceyx_debug_gpu_transfer_counters_reset(void) {}
