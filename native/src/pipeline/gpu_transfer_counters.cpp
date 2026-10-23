// gpu_transfer_counters.cpp — state of the process transfer counters. The
// contract is in gpu_transfer_counters.h.

#include "gpu_transfer_counters.h"

#include <atomic>

namespace ceyx {
namespace {

constexpr int kKindCount = 4;

struct Counters {
  std::atomic<uint64_t> bytes[kKindCount];
  std::atomic<uint64_t> operations[kKindCount];
};

// Leaked on purpose: decode threads can still note a transfer while static
// destructors run at process exit.
Counters &counters() {
  static Counters *instance = new Counters();
  return *instance;
}

}  // namespace

void gpu_transfer_note(GpuTransferKind kind, uint64_t bytes) {
  const int index = static_cast<int>(kind);
  if (index < 0 || index >= kKindCount) return;
  counters().bytes[index].fetch_add(bytes, std::memory_order_relaxed);
  counters().operations[index].fetch_add(1, std::memory_order_relaxed);
}

}  // namespace ceyx

extern "C" CEYX_FFI_EXPORT int32_t ceyx_debug_gpu_transfer_counters(uint64_t bytes_out[4],
                                                                    uint64_t counts_out[4]) {
  for (int index = 0; index < 4; ++index) {
    bytes_out[index] = ceyx::counters().bytes[index].load(std::memory_order_relaxed);
    counts_out[index] = ceyx::counters().operations[index].load(std::memory_order_relaxed);
  }
  return 0;
}

extern "C" CEYX_FFI_EXPORT void ceyx_debug_gpu_transfer_counters_reset(void) {
  for (int index = 0; index < 4; ++index) {
    ceyx::counters().bytes[index].store(0, std::memory_order_relaxed);
    ceyx::counters().operations[index].store(0, std::memory_order_relaxed);
  }
}
