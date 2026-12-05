// test_idle_funnel.cpp -- memory-reclamation campaign M1 (PARITY.md clause 4).
//
// Proves the idle funnel runs every step and moves the SAME counters on every
// leg. F1 needs no GPU and no file. F2-F4 need one decodable RAW (argv[1]).
// Default-on, local only: run by `ci.py prepush` (test-bare-binaries) before
// every push. Remote CI is compile-only (2026-09-07 decree; user ruling
// 2026-10-03).
//
// The process ends with ceyx_native_release_gpu (raw_ffi_api.h): without it
// Halide releases the GPU from this library's unload at exit, which faults in
// the Intel Vulkan driver on Windows (0xC0000409).
//
// Decodes go through the exported FFI entry (ceyx_decode_into_buffer), not the
// internal raw_pipeline_* functions: a Windows DLL exports only CEYX_FFI_EXPORT
// symbols, so the test links the same way on every leg.
//
// The funnel performance gates (slot refault cost, funnel call duration) are
// not in the suite: native/tools/perf/idle_funnel_perf.cpp (user ruling R15
// 2026-10-24, TEST_SUITE_90S_CONTRACT.md).
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "ceyx_decode_into.h"
#include "dng_ffi_api.h"
#include "gpu_capability.h"
#include "idle_funnel_support.h"
#include "raw_ffi_api.h"
#include "test_memory_instrument.h"
#include "test_report.h"

namespace {

using idle_funnel_support::FunnelCounters;
using idle_funnel_support::kMiB;
using idle_funnel_support::os_fresh_pages;
using idle_funnel_support::os_release_pages;
using idle_funnel_support::read_counters;
using idle_funnel_support::set_skip_cold_handoff;
using idle_funnel_support::touch_every_page;

constexpr const char kReportPrefix[] = "IdleFunnel";

bool decode_one(const char* path) {
  int32_t w = 0, h = 0;
  if (ceyx_probe_output_size(path, 0, &w, &h) != 0 || w <= 0 || h <= 0) {
    return false;
  }
  std::vector<uint8_t> dst(static_cast<size_t>(w) * h * 4);
  DngResult* r = ceyx_decode_into_buffer(path, 0, dst.data(), dst.size());
  const bool ok = r != nullptr && r->error_code == 0 && r->rgba_data == dst.data();
  if (r != nullptr) dng_free_result(r);
  return ok;
}

// The yuv420 sibling of decode_one: the planes live only on this format's path.
bool decode_one_yuv420(const char* path) {
  int32_t w = 0, h = 0;
  int64_t bytes = 0;
  if (ceyx_probe_output_size_format(path, 0, kCeyxOutputFormatYuv420, &w, &h, &bytes) != 0 || bytes <= 0) {
    return false;
  }
  std::vector<uint8_t> dst(static_cast<size_t>(bytes));
  CeyxYuv420PlaneDescriptor planes{};
  planes.struct_size = sizeof planes;
  DngResult* r = ceyx_decode_into_buffer_format(path, 0, dst.data(), dst.size(), kCeyxOutputFormatYuv420, &planes);
  const bool ok = r != nullptr && r->error_code == 0 && planes.plane_base[0] == dst.data();
  if (r != nullptr) dng_free_result(r);
  return ok;
}

void report(const char* name, bool ok, const char* detail) {
  test_report::report(kReportPrefix, name, ok, detail);
}

}  // namespace

int main(int argc, char** argv) {
  // F0: the process-end GPU release with no GPU context is a no-op and creates
  // nothing: a funnel pass right after it still finds no GPU runtime.
  ceyx_native_release_gpu();
  FunnelCounters a = read_counters();
  ceyx_native_idle_shrink(0);
  FunnelCounters b = read_counters();
  report("F0_release_gpu_creates_nothing_without_gpu",
         b.skipped - a.skipped == 1 && b.runs == a.runs && b.errors == a.errors, "");

  // F1: no GPU use yet -> the release step must SKIP and must not create a device.
  a = read_counters();
  const int64_t r1 = ceyx_native_idle_shrink(0);
  b = read_counters();
  report("F1_funnel_counts_once", b.funnel_calls - a.funnel_calls == 1, "");
  report("F1_release_skipped_without_gpu",
         b.skipped - a.skipped == 1 && b.runs == a.runs && b.errors == a.errors && r1 >= 0, "");

  // F5 / TC-1455 (memory-reclamation M4.1): the post-shrink page return is ONE
  // step inside the funnel and reports on every leg.
  {
    const FunnelCounters before = read_counters();
    (void)ceyx_native_idle_shrink(0);
    const FunnelCounters after = read_counters();
    const uint64_t moved = (after.page - before.page) +
                           (after.page_unavailable - before.page_unavailable);
    report("F5_page_return_once_per_funnel_call", moved == 1, "");
#if defined(__APPLE__) || defined(_WIN32) || (defined(__linux__) && defined(__GLIBC__))
    report("F5_page_return_ran_on_desktop", after.page - before.page == 1, "");
#endif
  }

  // F6 / TC-1458 (memory-reclamation M4.3): the one physical-memory source
  // answers a positive byte count on every leg that runs native tests locally.
  report("F6_physical_memory_bytes_positive", ceyx_physical_memory_bytes() > 0, "");

  // Layer A in isolation (spec §9.1): step 5 off for F7/F9 only, and the
  // toggle itself is checked — a skipped pass must move no step-5 counter.
  set_skip_cold_handoff(true);
  {
    const FunnelCounters s0 = read_counters();
    (void)ceyx_native_idle_shrink(0);
    const FunnelCounters s1 = read_counters();
    report("F7s_debug_toggle_skips_step5",
           s1.funnel_calls - s0.funnel_calls == 1 && s1.cold_ran == s0.cold_ran &&
               s1.cold_unavailable == s0.cold_unavailable &&
               s1.cold_refused == s0.cold_refused,
           "");
  }

  // F7 (user ruling 2026-10-25: memory returns 5 s after the app goes idle,
  // and the test measures the process memory used and proves its return). At
  // the 5 s idle mark the shared pool (idleFloor 0) frees every idle pooled
  // slot (CeyxNativeBufferPool.shrinkToFloor -> ceyx_pool_aligned_free), then
  // runs the funnel. Slots are GPU-visible memory wherever a device exists, so
  // the reading counts driver mappings (test_memory_instrument.h). Step 5 is
  // off here, so the drop is the slots' own memory, not a page-out. The return
  // is read through observe_process_memory_return (up to 3 s: the Mali driver
  // finishes returning freed slot memory about 1 s after the free).
  {
    constexpr size_t kSlot = 96 * kMiB;
    constexpr size_t kS = 2 * kSlot;
    const size_t r_before = process_resident_bytes();
    void *slots[2] = {ceyx_pool_aligned_alloc(kSlot), ceyx_pool_aligned_alloc(kSlot)};
    if (slots[0] == nullptr || slots[1] == nullptr) {
      report("F7_idle_slot_free_returns_process_memory", false, "ceyx_pool_aligned_alloc returned null");
      ceyx_pool_aligned_free(slots[0]);
      ceyx_pool_aligned_free(slots[1]);
    } else {
      touch_every_page(slots[0], kSlot);
      touch_every_page(slots[1], kSlot);
      const size_t r_used = process_resident_bytes();
      ceyx_pool_aligned_free(slots[0]);
      ceyx_pool_aligned_free(slots[1]);
      (void)ceyx_native_idle_shrink(0);
      const bool used_visible = r_used >= r_before + kS * 9 / 10;
      // A use that did not show is already a failure: no wait for its return.
      const size_t expected_after = used_visible ? r_used - kS * 9 / 10 : r_used;
      const ObservedReturn after = observe_process_memory_return(expected_after);
      char d[240];
      std::snprintf(d, sizeof d,
                    "process memory of 2 freed pool slots: before=%zu used=%zu after=%zu expected used>=%zu "
                    "after<=%zu waited_ms=%.0f",
                    r_before, r_used, after.bytes, r_before + kS * 9 / 10, expected_after, after.waited_ms);
      report("F7_idle_slot_free_returns_process_memory",
             used_visible && after.bytes <= expected_after, d);
    }
  }

  // F9 (user ruling 2026-10-25, F9 option a): ONE rule on every platform —
  // after the idle pass the freed memory is back, whether the allocator
  // returned it at free() or funnel step 3 (heap_page_return.cpp) trimmed it:
  // reading after the pass <= base + pinned blocks + tolerance. Fragmented on
  // purpose (every 3rd block stays allocated) so an allocator that keeps freed
  // blocks (macOS: 128 KiB blocks stay held after free) must be trimmed by
  // step 4b. The setup must visibly allocate, so the check is never vacuous.
  {
    constexpr size_t kBlock = 128 * 1024;
    constexpr int kCount = 512;
    constexpr int kPinStride = 3;
    constexpr size_t kTotal = kBlock * kCount;
    constexpr size_t kPinned = kBlock * ((kCount + kPinStride - 1) / kPinStride);
    constexpr size_t kReturnTolerance = 8 * kMiB;  // allocator bookkeeping and page rounding
    (void)ceyx_native_idle_shrink(0);  // settle earlier frees
    const size_t base = process_resident_bytes();
    std::vector<void *> blocks(kCount, nullptr);
    for (int i = 0; i < kCount; ++i) {
      blocks[i] = std::malloc(kBlock);
      if (blocks[i] != nullptr) std::memset(blocks[i], 0x33, kBlock);
    }
    const size_t r_used = process_resident_bytes();
    for (int i = 0; i < kCount; ++i) {
      if (i % kPinStride != 0) {
        std::free(blocks[i]);
        blocks[i] = nullptr;
      }
    }
    (void)ceyx_native_idle_shrink(0);
    const size_t r1 = process_resident_bytes();
    const bool used_visible = r_used >= base + kTotal * 9 / 10;
    const size_t limit = base + kPinned + kReturnTolerance;
    char d[240];
    std::snprintf(d, sizeof d,
                  "freed malloc blocks after idle pass: base=%zu used=%zu after=%zu expected used>=%zu after<=%zu",
                  base, r_used, r1, base + kTotal * 9 / 10, limit);
    report("F9_allocator_trim_returns_free_pages", used_visible && r1 <= limit, d);
    for (void *b : blocks) std::free(b);
  }
  set_skip_cold_handoff(false);  // Layer B (F10/G5) measures the real handoff

  // F10 (spec §5, Layer B): the cold-page handoff hands cold LIVE pages (not given to the
  // funnel) to the OS with content preserved. Win/Linux/Android: bytes must drop
  // and the pattern must survive the re-read. macOS/Windows: honest `unavailable`.
  {
    constexpr size_t kL = 256 * kMiB;
    // Default-initialized: the pattern loop below writes every byte, so no zero-fill pass first.
    std::unique_ptr<unsigned char[]> live(new unsigned char[kL]);
    for (size_t i = 0; i < kL; ++i) live[i] = static_cast<unsigned char>((i * 2654435761u) >> 24);
    const FunnelCounters c0 = read_counters();
    const size_t r0 = process_resident_bytes();
    const auto f10_t0 = std::chrono::steady_clock::now();
    (void)ceyx_native_idle_shrink(0);
    const double step5_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - f10_t0).count();
    const size_t r1 = process_resident_bytes();
    const FunnelCounters c1 = read_counters();
    bool intact = true;
    for (size_t i = 0; i < kL; i += 4099) {
      intact = intact && live[i] == static_cast<unsigned char>((i * 2654435761u) >> 24);
    }
    char d[200];
#if defined(__APPLE__) || defined(_WIN32)
    // Approved exception: step 5 must REPORT unavailable and move nothing.
    const bool ok = c1.cold_unavailable - c0.cold_unavailable == 1 &&
                    c1.cold_ran == c0.cold_ran && r0 < r1 + kL / 10 && intact;
    std::snprintf(d, sizeof d, "step5=unavailable r0=%zu r1=%zu intact=%d", r0, r1,
                  (int)intact);
#else
    // Linux/Android: swap/zram must exist or the pattern is not observable (FAIL, never SKIP).
    const bool ok = c1.cold_ran - c0.cold_ran == 1 && intact && r0 >= r1 + kL * 9 / 10;
    std::snprintf(d, sizeof d, "r0=%zu r1=%zu intact=%d ran=%llu step5_ms=%.2f", r0, r1, (int)intact,
                  (unsigned long long)(c1.cold_ran - c0.cold_ran), step5_ms);
#endif
    report("F10_cold_pages_handoff", ok, d);
  }

#if !defined(__APPLE__) && !defined(_WIN32)
  // Step 5 re-access gate (spec §5, frozen threshold).
  {
    using Clock = std::chrono::steady_clock;
    const auto ms_since = [](Clock::time_point t0) {
      return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    };
    char d[240];
    // G5 (Win/Linux/Android; macOS step 5 is `unavailable`): 256 MiB live data,
    // step 5, read+write all pages <= 2.0x a fresh 256 MiB write; pattern intact.
    {
      constexpr size_t kL = 256 * kMiB;
      // Default-initialized: the pattern loop below writes every byte, so no zero-fill pass first.
      std::unique_ptr<unsigned char[]> live(new unsigned char[kL]);
      for (size_t i = 0; i < kL; ++i) live[i] = static_cast<unsigned char>((i * 2654435761u) >> 24);
      const FunnelCounters g5c0 = read_counters();
      const size_t g5r0 = process_resident_bytes();
      const Clock::time_point step5_t0 = Clock::now();
      (void)ceyx_native_idle_shrink(0);
      const double step5_ms = ms_since(step5_t0);
      const size_t g5r1 = process_resident_bytes();
      const FunnelCounters g5c1 = read_counters();
      // User ruling R2: step 5 must have lowered resident memory by >= 0.9 x 256 MiB,
      // else the re-access cost below measures nothing ("not observable" FAIL).
      const bool step5_ran = g5c1.cold_ran - g5c0.cold_ran == 1;
      const bool observable = !step5_ran || g5r0 >= g5r1 + kL * 9 / 10;
      Clock::time_point t0 = Clock::now();
      bool intact = true;
      for (size_t i = 0; i < kL; i += 4096) {
        intact = intact && live[i] == static_cast<unsigned char>((i * 2654435761u) >> 24);
      }
      std::memset(live.get(), 0xC3, kL);
      const double reaccess = ms_since(t0);
      // Baseline (spec §9.1 option 1 (c), instrument fix): the old malloc'd
      // baseline read 0.00 ms on Windows -- stores into never-escaped malloc
      // memory may legally sink past the clock read, and a heap block may be
      // pre-faulted. Fresh OS pages make the timed write a real
      // 256 MiB first-touch workload.
      auto *f = static_cast<unsigned char *>(os_fresh_pages(kL));
      t0 = Clock::now();
      if (f != nullptr) std::memset(f, 0xC3, kL);
      const double fresh = ms_since(t0);
      const bool alloc_ok = f != nullptr && f[kL / 2] == 0xC3;
      if (f != nullptr) os_release_pages(f, kL);
      std::snprintf(d, sizeof d, "%sstep5_ms=%.2f fresh_ms=%.2f reaccess_ms=%.2f limit_ms=600 intact=%d g5r0=%zu g5r1=%zu",
                    observable ? "" : "not observable (step 5 did not drop resident >= 0.9x256MiB) ", step5_ms,
                    fresh, reaccess, (int)intact, g5r0, g5r1);
      // User ruling 2026-10-04 (supersedes 180 ms): absolute criterion, re-access of the 256 MiB buffer
      // <= 600 ms on every platform where step 5 runs; no ratio. fresh_ms is informational.
      constexpr double kMaxReaccessMs = 600.0;
      report("G5_cold_page_reaccess_cost",
             observable && alloc_ok && intact && reaccess <= kMaxReaccessMs, d);
    }
  }
#endif

  if (argc < 2) {
    test_report::reportSkip(kReportPrefix, "F2_F4", "no-raw-argument");
    return test_report::finish(kReportPrefix);
  }
  // F11/F12 (user ruling 2026-10-25): the memory a decode used is measured and
  // the idle pass must give it back. Process memory is read through
  // observe_process_memory_return (user ruling 2026-10-25, option b: the macOS
  // and Mali drivers finish returning freed GPU-touched memory 1-2 s after the
  // free). A decode must visibly use memory, or its return proves nothing.
  constexpr size_t kReturnToleranceBytes = 16 * kMiB;  // run_gpu_gates.py TOLERANCE_MIB_DEFAULT
  constexpr size_t kVisibleUseBytes = 2 * kReturnToleranceBytes;
  // State the first decode creates once and keeps for the life of the process
  // (GPU runtime, compiled kernels, library tables), measured after the
  // release finished: 38-41 MB macOS (M3 Ultra), 15 MB Android Adreno 750,
  // 60-61 MB Android Mali G925. A second decode does not grow it (F11).
  constexpr size_t kFirstDecodeKeptStateBytes = 80 * kMiB;
  // F2: after a real decode the GPU runtime exists -> the release step must RUN.
  // Step 5 stays off from here, as in F7: it would page out live memory too
  // (Linux/Android MADV_PAGEOUT), so a leak would
  // read as returned. F10/G5 measure step 5 itself.
  set_skip_cold_handoff(true);
  (void)ceyx_native_idle_shrink(0);  // return the F10/G5 buffers the allocator still holds
  const size_t first_floor = process_resident_bytes();
  if (!decode_one(argv[1])) {
    std::printf("[IdleFunnel] decode of %s failed\n", argv[1]);
    ceyx_native_release_gpu();
    return 2;  // a skipped real decode never reads as a pass
  }
  const size_t first_used = process_resident_bytes();
  a = read_counters();
  ceyx_native_idle_shrink(0);
  b = read_counters();
  report("F2_release_runs_after_gpu_use", b.runs - a.runs == 1 && b.errors == a.errors, "");
  // F3: an immediate second pass is harmless (nothing left to free).
  ceyx_native_idle_shrink(0);
  FunnelCounters c = read_counters();
  report("F3_second_pass_runs_without_error", c.runs - b.runs == 1 && c.errors == b.errors, "");
  // F12: the first decode's memory comes back down to the floor read before
  // any GPU use, plus the state the first decode keeps. This also settles the
  // floor F11 reads: without it the floor would still hold the first decode's
  // memory the driver had not returned yet.
  {
    const size_t expected_after = first_floor + kFirstDecodeKeptStateBytes;
    const bool used_visible = first_used >= first_floor + kVisibleUseBytes;
    const ObservedReturn after = observe_process_memory_return(used_visible ? expected_after : first_used);
    char d[240];
    std::snprintf(d, sizeof d,
                  "first decode process memory: floor=%zu used=%zu after=%zu expected used>=%zu after<=%zu "
                  "waited_ms=%.0f",
                  first_floor, first_used, after.bytes, first_floor + kVisibleUseBytes, expected_after,
                  after.waited_ms);
    report("F12_first_decode_memory_returned_after_idle", used_visible && after.bytes <= expected_after, d);
  }
  // F4: decoding after a release re-grows the pool and succeeds.
  // F11 / F13: process memory, and GPU device bytes where the adapter answers,
  // come back to the idle floor read before the decodes. F13 is F11 for the
  // yuv420 output format, so memory held only by yuv420 decodes is seen. Both
  // decodes release first, then ONE observation wait covers both: the wait
  // (1-2 s of asynchronous driver return) would otherwise be paid twice and
  // push the case over its limit. Each decode's own use and GPU return are
  // asserted separately; the process reading is the shared floor + tolerance.
  {
    uint64_t gpu_floor = 0, gpu_used = 0, gpu_after = 0, gpu_used_yuv = 0, gpu_after_yuv = 0;
    const size_t floor_bytes = process_resident_bytes();
    const bool gpu_readable = ceyx_debug_gpu_device_allocated_bytes(&gpu_floor) == 0;
    report("F4_decode_after_release_succeeds", decode_one(argv[1]), "");
    const size_t used_bytes = process_resident_bytes();
    (void)ceyx_debug_gpu_device_allocated_bytes(&gpu_used);
    ceyx_native_idle_shrink(0);
    (void)ceyx_debug_gpu_device_allocated_bytes(&gpu_after);
    const bool decoded_yuv = decode_one_yuv420(argv[1]);
    const size_t used_bytes_yuv = process_resident_bytes();
    (void)ceyx_debug_gpu_device_allocated_bytes(&gpu_used_yuv);
    ceyx_native_idle_shrink(0);
    (void)ceyx_debug_gpu_device_allocated_bytes(&gpu_after_yuv);
    const bool used_visible = used_bytes >= floor_bytes + kVisibleUseBytes ||
                              (gpu_readable && gpu_used >= gpu_floor + kVisibleUseBytes);
    // The rgba decode's process memory may not be back yet, so where GPU bytes
    // are readable the yuv420 use is read against the GPU bytes left after the
    // rgba release.
    const bool used_visible_yuv = gpu_readable ? gpu_used_yuv >= gpu_after + kVisibleUseBytes
                                               : used_bytes_yuv >= floor_bytes + kVisibleUseBytes;
    const size_t expected_after = floor_bytes + kReturnToleranceBytes;
    const ObservedReturn after =
        observe_process_memory_return(used_visible && used_visible_yuv ? expected_after : used_bytes_yuv);
    const bool process_returned = after.bytes <= expected_after;
    char d[340];
    std::snprintf(d, sizeof d,
                  "decode memory: process floor=%zu used=%zu after=%zu expected after<=%zu waited_ms=%.0f "
                  "gpu_readable=%d gpu floor=%llu used=%llu after=%llu expected used>=floor+%zu",
                  floor_bytes, used_bytes, after.bytes, expected_after, after.waited_ms, (int)gpu_readable,
                  (unsigned long long)gpu_floor, (unsigned long long)gpu_used, (unsigned long long)gpu_after,
                  kVisibleUseBytes);
    report("F11_decode_memory_returned_after_idle",
           used_visible && process_returned && (!gpu_readable || gpu_after <= gpu_floor + kReturnToleranceBytes), d);
    std::snprintf(d, sizeof d,
                  "yuv420 decode memory: process used=%zu after=%zu expected after<=%zu gpu_readable=%d "
                  "gpu used=%llu after=%llu expected used>=%llu",
                  used_bytes_yuv, after.bytes, expected_after, (int)gpu_readable,
                  (unsigned long long)gpu_used_yuv, (unsigned long long)gpu_after_yuv,
                  (unsigned long long)(gpu_after + kVisibleUseBytes));
    report("F13_yuv420_decode_memory_returned_after_idle",
           decoded_yuv && used_visible_yuv && process_returned &&
               (!gpu_readable || gpu_after_yuv <= gpu_floor + kReturnToleranceBytes),
           d);
  }
  ceyx_native_release_gpu();
  return test_report::finish(kReportPrefix);
}
