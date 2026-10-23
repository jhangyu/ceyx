// gpu_transfer_counters.h — process-wide counters of bytes and operations moved
// between host and GPU memory, per transfer kind.
//
// WHY: the discrete-GPU gates assert how many bytes each decode moves and in
// which direction. Every code path that copies image data calls
// gpu_transfer_note() at the copy, so the counters are the single source of
// truth for "how much data moved".
//
// Counters are relaxed atomics: one byte total and one operation count per kind.
// The state lives in src/pipeline/gpu_transfer_counters.cpp (one definition in
// the shipped library), so a test executable linked against the library reads
// the SAME counters the decode path writes.

#ifndef CEYX_GPU_TRANSFER_COUNTERS_H
#define CEYX_GPU_TRANSFER_COUNTERS_H

#include <cstdint>

#include "ceyx_ffi_export.h"

namespace ceyx {

// Values are stable: they index the arrays of ceyx_debug_gpu_transfer_counters().
enum class GpuTransferKind : int {
  kHostToDevice = 0,
  kDeviceToHost = 1,
  kDeviceToDevice = 2,
  kCpuCopy = 3,
};

// Records one transfer of `bytes` bytes of the given kind.
void gpu_transfer_note(GpuTransferKind kind, uint64_t bytes);

}  // namespace ceyx

// Writes bytes and operation counts, indexed by GpuTransferKind. Returns 0.
extern "C" CEYX_FFI_EXPORT int32_t ceyx_debug_gpu_transfer_counters(uint64_t bytes_out[4],
                                                                    uint64_t counts_out[4]);
// Sets every counter to zero.
extern "C" CEYX_FFI_EXPORT void ceyx_debug_gpu_transfer_counters_reset(void);

#endif  // CEYX_GPU_TRANSFER_COUNTERS_H
