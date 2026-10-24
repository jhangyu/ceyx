// test_concurrent_decode.cpp — the concurrent-vs-serial correctness gate.
//
// Decodes each input DNG and dumps interleaved RGB8 to
// <out_dir>/decode_<index>.raw, where <index> is the file's ARGUMENT position
// (among non-flag arguments), not its completion order — so a serial run and a
// concurrent run produce index-comparable dumps for stage4_channel_compare.py.
// A sidecar <out_dir>/decode_<index>.dims records "<width> <height>" so the
// comparison driver can pass the right --width/--height for mixed-resolution
// corpora (stage4_channel_compare.py defaults to 6000x4000).
//
// Usage:
//   test_concurrent_decode <out_dir> <threads> [--warmup] [--repeat R]
//                          [--prime P] [--no-dump] [--alternate-rounds K]
//                          [--wide-repeat R] <dng_file>...
// --no-dump skips the first-pass dumps, so a throughput measurement times
// decodes only (a dump is a full-resolution file write that overlaps the
// other lanes' decodes when threads > 1). --alternate-rounds K runs K rounds
// of one burst at width 1 and one at <threads> in this process, order flipped
// each round (the throughput gate's segments). Each burst prints
// "COMPLETIONS index=<b> threads=<N> ms=<t1>,<t2>,..." -- the sorted times,
// from the burst start, at which each decode returned; the gate cuts them
// into windows of consecutive completions (a continuous stream).
// Exit 0 iff every decode succeeded AND every pool is fully checked in.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ceyx_decode_into.h"
#include "dng_pipeline.h"
#include "dng_pipeline_config.h"
#include "pipeline/concurrent_dng_host.h"
#include "raw_file_router.h"
#include "raw_gpu_pipeline.h"

namespace {

// Invariant: PerformAreaTaskThreads() divides the
// area-task fan-out by the in-flight decode count, floored at 1, and does so
// AFTER the explicit > env > hardware_concurrency chain resolves. The host is
// constructed exactly the way production constructs it — a non-zero explicit
// requestedThreads_ (dng_pipeline.cpp passes kDefaultAreaThreads by default)
// — so this exercises the branch production actually takes rather than the
// zero-argument fallback, which is the mistake N2 calls out.
int runThreadsDivisorTest() {
  const uint32_t hwRaw = std::thread::hardware_concurrency();
  const uint32_t hw = hwRaw > 0 ? hwRaw : 1;
  int failures = 0;
  // Two production-shaped constructions, both with a non-zero explicit
  // requestedThreads_ (the branch production takes):
  //   requested = kDefaultAreaThreads (20) — the literal default in
  //       dng_pipeline.cpp when DNG_AREA_THREADS is unset.
  //   requested = hardware_concurrency() — what DNG_AREA_THREADS=<hw> yields,
  //       and the case in which the AC's "hardware_concurrency() / T" is the
  //       expected value literally. With requested=20 on a machine with more
  //       than 20 logical cores the hw ceiling does not bind, so the resolved
  //       base is 20 and the expected value is 20/T; expecting hw/T there
  //       would be asserting a number the resolution chain never produces.
  const uint32_t requestedCases[2] = {PipelineConfig::kDefaultAreaThreads, hw};
  for (uint32_t requested : requestedCases) {
    for (size_t T : {size_t{1}, size_t{2}, size_t{4}}) {
      ConcurrentDngHost host(requested);
      host.setInFlightOverrideForTest(T);
      const uint32_t got = host.PerformAreaTaskThreads();
      const uint32_t base = requested < hw ? requested : hw;  // ceiling at :62
      uint32_t want = base / static_cast<uint32_t>(T);
      if (want < 1) want = 1;
      const bool ok = (got == want);
      std::printf("[threads-test] requested=%u T=%zu hw=%u base=%u -> %u "
                  "(want %u) %s\n",
                  requested, T, hw, base, got, want, ok ? "OK" : "FAIL");
      if (!ok) ++failures;
    }
  }
  // Divisor must never produce zero: a zero thread count deadlocks the area
  // task. Probe with an in-flight count far above hardware_concurrency().
  {
    ConcurrentDngHost host(PipelineConfig::kDefaultAreaThreads);
    host.setInFlightOverrideForTest(static_cast<size_t>(hw) * 64 + 7);
    const uint32_t got = host.PerformAreaTaskThreads();
    const bool ok = (got >= 1);
    std::printf("[threads-test] T=%u (oversubscribed) -> %u (want >=1) %s\n",
                hw * 64 + 7, got, ok ? "OK" : "FAIL");
    if (!ok) ++failures;
  }
  std::printf("THREADS_DIVISOR failures=%d\n", failures);
  std::fflush(stdout);
  return failures == 0 ? 0 : 1;
}

// Write interleaved RGB8. The fused path hands back RGBA8; drop alpha.
bool writeRgb(const std::string &path, const DngPipelineResult &r) {
  const size_t pixels = static_cast<size_t>(r.width) * r.height;
  std::vector<uint8_t> rgb(pixels * 3);
  if (r.rgba_ptr) {
    for (size_t p = 0; p < pixels; ++p) {
      rgb[p * 3 + 0] = r.rgba_ptr[p * 4 + 0];
      rgb[p * 3 + 1] = r.rgba_ptr[p * 4 + 1];
      rgb[p * 3 + 2] = r.rgba_ptr[p * 4 + 2];
    }
  } else {
    return false;
  }
  FILE *fh = std::fopen(path.c_str(), "wb");
  if (!fh) return false;
  const size_t wrote = std::fwrite(rgb.data(), 1, rgb.size(), fh);
  std::fclose(fh);
  return wrote == rgb.size();
}

void writeDims(const std::string &path, const DngPipelineResult &r) {
  FILE *fh = std::fopen(path.c_str(), "w");
  if (!fh) return;
  std::fprintf(fh, "%u %u\n", r.width, r.height);
  std::fclose(fh);
}

// CONCURRENCY OWNERSHIP GAUGE — this is what replaces the process-wide
// native RGBA pool checked-out-count leak assertion that used to run
// after the thread join.
//
// Why the old assertion cannot simply be kept: it counted buffers checked out
// of a pool that no longer exists. Under caller ownership the equivalent, and
// strictly stronger, property is per-buffer rather than per-process:
//   (1) every decode wrote into the address THIS test dispatched to it
//       (g_ownershipViolations == 0), and
//   (2) every dispatched address was reclaimed exactly once
//       (g_reclaimed == g_dispatched).
// A pool count of zero could not distinguish "no buffer was taken" from "one
// was taken and returned", and could not see two decodes sharing one buffer at
// all -- which is precisely the concurrency bug this gate exists to catch.
//
// The process-wide half of the original gauge's coverage is NOT dropped: it is
// carried on the Dart side by CeyxNativeBufferPool.debugLiveAddresses /
// debugTotalLiveAddresses (commit 4da9661), which counts live
// addresses across every isolate. Native side = per-buffer identity and
// reclaim-exactly-once; Dart side = process-wide live-address count. Together
// they cover strictly more than the single native counter did.
std::atomic<size_t> g_dispatched{0};
std::atomic<size_t> g_reclaimed{0};
std::atomic<size_t> g_ownershipViolations{0};

// Both routes decode into a TEST-OWNED destination from ceyx_pool_aligned_alloc
// (the GPU-visible host memory the Dart pool slots use, so the throughput gate
// measures the production destination path, not the extra delivery copy a
// plain malloc destination takes). The RAW route via
// raw_pipeline_decode_file_into, the DNG route via
// dng_pipeline_decode_to_rgb_into. Both are freed directly with
// ceyx_pool_aligned_free. There is no longer a pool-release arm here at all --
// deliberately, per invariant I1: releasing a caller-owned address into a
// native pool is the exact corruption this campaign removes, so the code path
// that could do it is gone rather than guarded.
void releaseResult(DngPipelineResult &r, uint8_t *callerOwnedBuf = nullptr) {
  if (callerOwnedBuf) {
    if (r.rgba_ptr != nullptr && r.rgba_ptr != callerOwnedBuf) {
      g_ownershipViolations.fetch_add(1, std::memory_order_relaxed);
    }
    ceyx_pool_aligned_free(callerOwnedBuf);
    g_reclaimed.fetch_add(1, std::memory_order_relaxed);
    r.rgba_ptr = nullptr;
    return;
  }
  // No caller buffer means the decode failed before one was dispatched; there
  // is nothing to reclaim and nothing may be released to any pool.
  r.rgba_ptr = nullptr;
}

// Dual-route. ARW is the workload that motivated the parallel-decode
// campaign, but it is a structurally separate C++ path: dng_pipeline.cpp never
// calls raw_file_router/raw_gpu_pipeline, so this harness previously failed
// every non-DNG input with kDngErrParseFailed (-2).
//
// ROUTING DISCRIMINATOR: raw_probe_file (raw_file_router.h:35) — the magic-byte
// content probe, which is what production itself uses (raw_gpu_pipeline.cpp:620
// calls it inside the generic route). Deliberately NOT an extension switch: a
// harness whose routing can drift from production's would eventually measure a
// path the app never takes, invisibly.
//
// One documented difference for anyone reading a bench number produced here:
// the APP picks between the two C entry points by extension, in Dart
// (plugin/lib/src/raw_route.dart:3-8 describes that as the app-level
// pre-filter, with "the authoritative route decision stays native"). This
// harness content-probes instead, which is STRICTER than the app rather than
// divergent from it — it defers to the same native probe the generic route
// applies anyway.
//
// The RAW result is normalised into DngPipelineResult so writeRgb/writeDims/
// releaseResult are shared verbatim. Ownership now DIFFERS by route: the DNG
// branch hands back a pool-owned RGBA8 buffer released by
// the native RGBA pool; the RAW branch (below) hands back a test-owned
// pool-aligned buffer via raw_pipeline_decode_file_into
// that releaseResult must free directly, never release to any
// pool — callers thread outCallerBuf through to releaseResult to keep that
// distinction correct at every call site.
//
// The DNG branch is bit-for-bit the previous call and must stay so — the
// frozen DNG colour baseline is validated against this binary.
// outCallerBuf: set to the caller-owned buffer address when the RAW generic route
// is taken, nullptr otherwise (including every failure path and the DNG
// branch). Callers MUST pass the returned value through to releaseResult
// (never release it to any native pool directly) and MUST NOT free it themselves
// on the success path — releaseResult owns that.
bool decodeRouted(const char *path, DngPipelineResult &r,
                   uint8_t **outCallerBuf) {
  *outCallerBuf = nullptr;
  RawRoute route = kRawRouteUnknown;
  const RawErrorCode probe_rc = raw_probe_file(path, &route);
  if (probe_rc == kRawSuccess && route == kRawRouteGeneric) {
    // Mirrors the production develop-parameter construction in
    // raw_ffi_api.cpp:48-52 exactly; max_dim 0 == full resolution.
    RawDevelopParams develop{};
    develop.exposure_ev = 0.0f;
    develop.tone_curve_strength = 1.0f;
    develop.output_space = kRawOutputColorSpaceSrgb;
    develop.max_output_long_edge = 0u;

    // Migrated off the null-destination
    // raw_pipeline_decode_file, which reaches the RGBA pool's OWNING
    // checkout — a mode that must be unreachable. This is
    // the last test-side caller of that route. Probe the extent, allocate a
    // test-owned buffer, decode into it via the caller-buffer sibling
    // (raw_gpu_pipeline.h) added in commit 20b041d.
    uint32_t probeW = 0, probeH = 0;
    const RawErrorCode probeRc =
        raw_pipeline_probe_output_size(path, 0, &probeW, &probeH);
    if (probeRc != kRawSuccess || probeW == 0 || probeH == 0) {
      r.error_code = static_cast<int32_t>(probeRc);
      return false;
    }
    const size_t capacity = static_cast<size_t>(probeW) * probeH * 4;
    uint8_t *buf = static_cast<uint8_t *>(ceyx_pool_aligned_alloc(capacity));
    if (!buf) {
      r.error_code = static_cast<int32_t>(kRawErrAllocationFailed);
      return false;
    }

    RawPipelineResult raw{};
    const RawErrorCode rc =
        raw_pipeline_decode_file_into(path, develop, buf, capacity, raw);
    if (rc != kRawSuccess || !raw.rgba_ptr) {
      ceyx_pool_aligned_free(buf);
      r.error_code = static_cast<int32_t>(rc);
      return false;
    }
    r.rgba_ptr = raw.rgba_ptr;  // == buf; test-owned, freed via releaseResult
    r.rgba_size = raw.rgba_size;
    r.width = raw.width;
    r.height = raw.height;
    r.error_code = 0;
    *outCallerBuf = buf;
    g_dispatched.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  // Probe failure falls through to the DNG path on purpose: the DNG decoder
  // produces the specific error, rather than this harness inventing one.
  // Was dng_pipeline_decode_to_rgb_sized(path, 0, r), whose rgba_ptr came
  // from the native RGBA pool. With the pool retired, the DNG branch acquires
  // its output the same way the RAW branch above already does: probe, allocate a
  // TEST-OWNED buffer, decode into it. Both routes now return caller-owned
  // memory, so releaseResult has exactly one ownership rule instead of two.
  //
  // The pixels are unchanged: _into runs the same sized decode with the same
  // max_dim 0, it only writes them somewhere the test owns. The frozen DNG
  // colour baseline is validated against this binary and stays valid.
  {
    DngPipelineResult probe;
    if (!dng_pipeline_probe_output_size(path, 0, probe) ||
        probe.error_code != 0 || probe.width == 0 || probe.height == 0) {
      r.error_code = probe.error_code != 0 ? probe.error_code : -2;
      return false;
    }
    const size_t capacity =
        static_cast<size_t>(probe.width) * static_cast<size_t>(probe.height) * 4;
    uint8_t *buf = static_cast<uint8_t *>(ceyx_pool_aligned_alloc(capacity));
    if (!buf) {
      r.error_code = -12;   // allocation failure
      return false;
    }
    if (!dng_pipeline_decode_to_rgb_into(path, 0, buf, capacity, r) ||
        r.error_code != 0 || !r.rgba_ptr) {
      ceyx_pool_aligned_free(buf);
      r.rgba_ptr = nullptr;
      return false;
    }
    if (r.rgba_ptr != buf) {
      // A native allocation happened behind the decode; the whole point of the
      // pool retirement is that this cannot occur. Fail loudly rather than
      // leak or double-free.
      std::fprintf(stderr,
                   "[concurrent] DNG route did not use the caller's buffer\n");
      ceyx_pool_aligned_free(buf);
      r.rgba_ptr = nullptr;
      r.error_code = -13;
      return false;
    }
    *outCallerBuf = buf;
    g_dispatched.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
}

} // namespace

int main(int argc, char **argv) {
  // The gate driver needs N before it can oversubscribe by
  // two, so this has to work without any decode arguments.
  if (argc >= 2 && std::string(argv[1]) == "--print-slots") {
    std::printf("%zu\n", dng_decode_slot_count());
    return 0;
  }
  if (argc >= 2 && std::string(argv[1]) == "--threads-test") {
    return runThreadsDivisorTest();
  }
  // R4 item 1: configure the native slot count BEFORE any decode, so the
  // existing `bodyHighWater <= slots` assertion below is exercised at N != 4.
  //
  // Consumed as argv rather than an env var so the artifact records the exact
  // command that produced the number.
  //
  // Ruling r-6: the effective count MUST equal the requested one for any value
  // in [1, kAbsoluteMaxDecodeSlots]. If it does not, that is a FAILURE —
  // nothing is permitted to narrow the user's request. Do NOT re-run at a
  // lower value to obtain a pass; fix the clamp that was reintroduced.
  //
  // This calls the C++-linkage bridge dng_decode_resize_slots() rather than
  // the C ABI dng_decode_configure_slots(). Deliberate: this target's source
  // list (cmake/tests.cmake) contains the pipeline TUs but NOT
  // src/ffi/dng_ffi_api.cpp, so the C ABI symbol would be undefined at link.
  // The C ABI is covered by test_slot_config, which links the real dylib.
  // The bridge is the same code path minus the clamp, and the clamp is
  // precisely what must not narrow anything here.
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string(argv[i]) == "--configure-slots") {
      const int requested = std::atoi(argv[i + 1]);
      dng_decode_resize_slots(static_cast<size_t>(requested < 1 ? 1
                                                                : requested));
      const size_t effective = dng_decode_slot_count();
      std::printf("[concurrent] configured slots requested=%d effective=%zu\n",
                  requested, effective);
      if (effective != static_cast<size_t>(requested)) {
        std::fprintf(stderr,
                     "[concurrent] SLOT_REQUEST_NOT_HONOURED requested=%d "
                     "effective=%zu (ruling r-6 forbids any clamp)\n",
                     requested, effective);
        return 1;
      }
      // Drop the consumed pair so the positional parsing below is unchanged.
      for (int j = i; j + 2 < argc; ++j) argv[j] = argv[j + 2];
      argc -= 2;
      break;
    }
  }
  if (argc < 4) {
    std::fprintf(stderr,
                 "usage: %s <out_dir> <threads> [--warmup] [--repeat R] "
                 "[--require-stage3-route] [--prime P] [--no-dump] [--alternate-rounds K] [--wide-repeat R] <dng_file>...\n",
                 argv[0]);
    return 2;
  }
  const std::string outDir = argv[1];
  const int threads = std::atoi(argv[2]);
  if (threads < 1) return 2;

  bool warmupThread = false;
  // Assert that the corpus actually exercised the Stage-3
  // workspace route. Opt-in, because a single-file serial reference process
  // over a non-Bayer file legitimately does not reach it.
  bool requireStage3Route = false;
  bool dumpOutputs = true;
  int alternateRounds = 0;
  int wideRepeat = 0;
  int repeat = 1;
  // Number of SERIAL decodes to run, to completion, before
  // the concurrent burst starts. This is the only way to express the shape that
  // discriminates the M1 fix: the prime decode both sets the process-global
  // `warmed` key AND grows exactly one slot's poly3_scratch, so the burst that
  // follows puts FRESH slots behind an ALREADY-CLOSED gate. With all threads
  // starting together (the previous behaviour) they race through the gate
  // before any of them inserts the key, and the pre-M1 code pre-grows too —
  // which is why the earlier 8-decode run was green either way.
  int primeCount = 0;
  std::vector<std::string> files;
  for (int i = 3; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--warmup") {
      warmupThread = true;
    } else if (a == "--no-dump") {
      dumpOutputs = false;
    } else if (a == "--alternate-rounds") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "--alternate-rounds needs a value\n");
        return 2;
      }
      alternateRounds = std::atoi(argv[++i]);
      if (alternateRounds < 1) return 2;
    } else if (a == "--wide-repeat") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "--wide-repeat needs a value\n");
        return 2;
      }
      wideRepeat = std::atoi(argv[++i]);
      if (wideRepeat < 1) return 2;
    } else if (a == "--require-stage3-route") {
      requireStage3Route = true;
    } else if (a == "--prime") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "--prime needs a value\n");
        return 2;
      }
      primeCount = std::atoi(argv[++i]);
      if (primeCount < 0) return 2;
    } else if (a == "--repeat") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "--repeat needs a value\n");
        return 2;
      }
      repeat = std::atoi(argv[++i]);
      if (repeat < 1) return 2;
    } else {
      files.emplace_back(a);
    }
  }
  if (files.empty()) {
    std::fprintf(stderr, "no input files\n");
    return 2;
  }

  // Serial prime phase. Runs to completion before any
  // worker thread exists, so the burst below starts with the `warmed` gate
  // already closed and only ONE slot pre-grown.
  for (int p = 0; p < primeCount; ++p) {
    const std::string &f = files[static_cast<size_t>(p) % files.size()];
    DngPipelineResult r{};
    uint8_t *callerBuf = nullptr;
    std::fprintf(stderr, "[prime %d/%d] %s\n", p + 1, primeCount, f.c_str());
    std::fflush(stderr);
    if (!decodeRouted(f.c_str(), r, &callerBuf)) {
      std::fprintf(stderr, "[concurrent] prime decode failed %s err=%d\n",
                   f.c_str(), r.error_code);
      releaseResult(r, callerBuf);
      return 1;
    }
    releaseResult(r, callerBuf);
  }
  if (primeCount > 0) {
    std::fprintf(stderr, "[prime] done, burst starts now\n");
    std::fflush(stderr);
  }

  std::atomic<size_t> next{0};
  std::atomic<int> failures{0};
  // Invariant 1 (R7): never more than N contexts live at once, even with more
  // caller threads than slots. Sampled from the decode loop; the pool's own
  // high-water counter (checked after the join) is the authoritative figure,
  // because a sample taken here can miss a peak that occurred between calls.
  std::atomic<size_t> maxObservedInFlight{0};
  std::atomic<bool> decodesDone{false};

  // Gate G0: a warmup thread looping dng_pipeline_warmup_for_size at varying
  // sizes for the duration, so warmup-vs-decode (the race the mutex was
  // introduced to close) is exercised, not just decode-vs-decode.
  std::thread warmer;
  if (warmupThread) {
    warmer = std::thread([&]() {
      static const int32_t kSizes[][2] = {
          {6000, 4000}, {4000, 3000}, {6048, 4024}, {2048, 1536}};
      size_t k = 0;
      while (!decodesDone.load(std::memory_order_acquire)) {
        const int32_t w = kSizes[k % 4][0];
        const int32_t h = kSizes[k % 4][1];
        ++k;
        if (!dng_pipeline_warmup_for_size(w, h)) {
          std::fprintf(stderr, "[concurrent] warmup failed %dx%d\n", w, h);
          failures.fetch_add(1);
          return;
        }
      }
    });
  }

  // One burst at `threads`, or with --alternate-rounds K, K rounds of one
  // burst at width 1 and one at `threads`, the order flipped every round.
  // --wide-repeat R sets the repeat of the wider bursts (default --repeat).
  std::vector<int> burstWidths;
  if (alternateRounds == 0) burstWidths.push_back(threads);
  for (int k = 0; k < alternateRounds; ++k) {
    burstWidths.push_back(k % 2 == 0 ? 1 : threads);
    burstWidths.push_back(k % 2 == 0 ? threads : 1);
  }
  for (size_t burst = 0; burst < burstWidths.size(); ++burst) {
  const int width = burstWidths[burst];
  const size_t total = files.size() * static_cast<size_t>(
      width > 1 && wideRepeat > 0 ? wideRepeat : repeat);
  next.store(0);
  std::vector<std::thread> pool;
  std::mutex completionsMutex;
  std::vector<double> completionsMs;
  const auto burstStart = std::chrono::steady_clock::now();
  for (int t = 0; t < width; ++t) {
    pool.emplace_back([&]() {
      for (;;) {
        const size_t slot = next.fetch_add(1);
        if (slot >= total) return;
        const size_t i = slot % files.size();
        DngPipelineResult r{};
        uint8_t *callerBuf = nullptr;
        if (!decodeRouted(files[i].c_str(), r, &callerBuf)) {
          std::fprintf(stderr, "[concurrent] decode failed %s err=%d\n",
                       files[i].c_str(), r.error_code);
          failures.fetch_add(1);
          releaseResult(r, callerBuf);
          continue;
        }
        {
          const double doneMs = std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - burstStart).count();
          std::lock_guard<std::mutex> lock(completionsMutex);
          completionsMs.push_back(doneMs);
        }
        {
          const size_t now = dng_decode_in_flight_count();
          size_t prev = maxObservedInFlight.load();
          while (now > prev &&
                 !maxObservedInFlight.compare_exchange_weak(prev, now)) {}
        }
        // DUMP ONLY ON THE FIRST PASS (slot < files.size()).
        //
        // With --repeat R the work queue is R*N slots and the file index is
        // slot % N, so passes 2..R revisit the same indices. Writing on every
        // pass let two threads open and write the SAME decode_<i>.raw
        // concurrently, outside any lock — which could fabricate a pixel
        // mismatch out of interleaved writes, or mask a real one by having the
        // last writer overwrite a corrupt dump with a good one. Either way the
        // gate's own instrument would be producing the signal it is supposed
        // to be measuring.
        //
        // Every slot still DECODES, so the repeats keep exercising pool
        // growth/reuse/eviction exactly as intended; only the dump is
        // first-pass-only, which is all the comparison needs.
        if (dumpOutputs && burst == 0 && slot < files.size()) {
          char name[64];
          std::snprintf(name, sizeof(name), "/decode_%zu.raw", i);
          if (!writeRgb(outDir + name, r)) {
            std::fprintf(stderr, "[concurrent] write failed index %zu\n", i);
            failures.fetch_add(1);
          }
          std::snprintf(name, sizeof(name), "/decode_%zu.dims", i);
          writeDims(outDir + name, r);
        }
        releaseResult(r, callerBuf);
      }
    });
  }
  for (auto &th : pool) th.join();
  std::sort(completionsMs.begin(), completionsMs.end());
  std::string line = "COMPLETIONS index=" + std::to_string(burst) + " threads=" + std::to_string(width) + " ms=";
  for (size_t k = 0; k < completionsMs.size(); ++k) {
    char value[32];
    std::snprintf(value, sizeof(value), k == 0 ? "%.1f" : ",%.1f", completionsMs[k]);
    line += value;
  }
  std::fprintf(stderr, "%s\n", line.c_str());
  }
  decodesDone.store(true, std::memory_order_release);
  if (warmer.joinable()) warmer.join();

  // Ownership gauge, replacing the RGBA pool's checked-out count (see the
  // long note on g_dispatched above for why this is stronger, and for which
  // half of the original coverage now lives on the Dart side).
  //
  // (1) Every decode wrote into the address this test dispatched to it. A
  //     violation is how "two decodes share one buffer" manifests under
  //     caller ownership -- the same bug the old pool-leak line was watching
  //     for, observed directly instead of through a free-list count.
  const size_t ownershipViolations =
      g_ownershipViolations.load(std::memory_order_relaxed);
  if (ownershipViolations != 0) {
    std::fprintf(stderr, "[concurrent] buffer ownership violated: %zu decode(s) "
                         "did not write into the caller's buffer\n",
                 ownershipViolations);
    failures.fetch_add(1);
  }
  // (2) Every dispatched buffer was reclaimed exactly once. Unequal counts mean
  //     a leak (reclaimed < dispatched) or a double reclaim (reclaimed >
  //     dispatched) on some exit path -- the property the old leak check owned.
  const size_t dispatched = g_dispatched.load(std::memory_order_relaxed);
  const size_t reclaimed = g_reclaimed.load(std::memory_order_relaxed);
  if (dispatched != reclaimed) {
    std::fprintf(stderr,
                 "[concurrent] buffer reclaim mismatch: dispatched=%zu "
                 "reclaimed=%zu\n",
                 dispatched, reclaimed);
    failures.fetch_add(1);
  }
  // Printed unconditionally so a run that dispatched NOTHING is visible rather
  // than passing silently -- dispatched==reclaimed==0 satisfies the equality
  // above, so the equality alone is not a sufficient gate.
  std::fprintf(stderr, "[concurrent] buffers dispatched=%zu reclaimed=%zu "
                       "ownership_violations=%zu\n",
               dispatched, reclaimed, ownershipViolations);
  if (dispatched == 0) {
    std::fprintf(stderr, "[concurrent] no buffers were dispatched -- the "
                         "ownership gauge observed nothing\n");
    failures.fetch_add(1);
  }

  // With N slots and N+2 caller threads, at most N contexts may
  // ever have been live. The pool's high-water counter is incremented under the
  // same lock that hands out slots, so it cannot miss a peak.
  const size_t slots = dng_decode_slot_count();
  const size_t poolHighWater = dng_decode_max_in_flight_observed();

  // The LOAD-BEARING assertions are these two, because they
  // are maintained by the decode body, not by the pool auditing its own free
  // list. `poolHighWater <= slots` is an invariant of the pool's data structure
  // and cannot fail; a pool that handed one context to two callers would keep
  // it green. bodyAliases is exactly that failure, and bodyHighWater counts
  // decodes actually executing.
  const size_t bodyHighWater = dng_decode_body_max_in_flight();
  const size_t bodyAliases = dng_decode_body_alias_events();
  if (bodyHighWater > slots) {
    std::fprintf(stderr,
                 "[concurrent] slot bound violated (decode body): %zu > %zu\n",
                 bodyHighWater, slots);
    failures.fetch_add(1);
  }
  if (bodyAliases != 0) {
    std::fprintf(stderr,
                 "[concurrent] context aliasing: %zu decode(s) found their "
                 "DecodeContext already occupied\n",
                 bodyAliases);
    failures.fetch_add(1);
  }
  // Stage-3 workspace exclusivity, and the coverage check that
  // makes an unexercised route fail loudly instead of passing silently.
  //
  // An earlier run of this gate was GREEN against a deliberately shared
  // process-wide Stage-3 workspace. Root cause:
  // only Bayer files reach the
  // Stage-3 workspace, the corpus held exactly one Bayer file, so every decode
  // that could touch the shared buffer decoded the SAME image and wrote
  // identical bytes. The pixel compare was not weak — it was measuring a
  // property that could not differ.
  //
  // These two assertions do not depend on the corpus holding differing data,
  // on the race window being hit, or on DNG_RACE_DELAY_US:
  //   aliasEvents  — a second live decode registered a workspace already owned.
  //   registrations — how many decodes reached the route at all. Zero here
  //                   means the alias assertion above asserted NOTHING, so it
  //                   is a FAILURE, not a pass. That silent pass is exactly the
  //                   defect that produced the 2026-09-03 green.
  const size_t s3Aliases = dng_stage3_workspace_alias_events();
  const size_t s3Registrations = dng_stage3_workspace_registrations();
  if (s3Aliases != 0) {
    std::fprintf(stderr,
                 "[concurrent] STAGE-3 WORKSPACE ALIASING: %zu decode(s) were "
                 "handed a Stage-3 workspace already owned by another live "
                 "decode\n",
                 s3Aliases);
    failures.fetch_add(1);
  }
  // Scope note (found by this assertion firing on its first run): coverage is a
  // property of a GATE RUN over the whole corpus, not of every process.
  // task2_serial_ref.sh decodes ONE FILE PER PROCESS, and a lone non-Bayer file
  // legitimately never reaches the Stage-3 route — failing there would be a
  // false alarm. So the requirement is opt-in: the concurrent gate driver,
  // which knows its corpus is supposed to cover the route, passes
  // --require-stage3-route. The alias assertion above stays unconditional
  // because it is valid in every configuration.
  if (requireStage3Route && s3Registrations == 0) {
    std::fprintf(stderr,
                 "[concurrent] ROUTE NOT EXERCISED: no decode reached the "
                 "Stage-3 workspace (route: decodeStages isBayer -> "
                 "runHalideStage3And4Fused / runHalideStage3ForBayer). The "
                 "Stage-3 aliasing assertion therefore certified nothing. The "
                 "corpus needs at least one Bayer/lossless DNG; a corpus of "
                 "only non-Bayer files bypasses this route entirely.\n");
    failures.fetch_add(1);
  }
  std::printf("STAGE3_WORKSPACE alias_events=%zu registrations=%zu\n",
              s3Aliases, s3Registrations);

  // Kept for cross-checking only: if the pool's own count and the decode-body
  // count disagree, one of the two instruments is wrong and the run is not
  // evidence of anything.
  if (poolHighWater > slots) {
    std::fprintf(stderr, "[concurrent] slot bound violated: %zu > %zu\n",
                 poolHighWater, slots);
    failures.fetch_add(1);
  }
  if (maxObservedInFlight.load() > slots) {
    std::fprintf(stderr,
                 "[concurrent] slot bound violated (sampled): %zu > %zu\n",
                 maxObservedInFlight.load(), slots);
    failures.fetch_add(1);
  }

  // The "Stage4 scratch free list never exceeds its cap" check
  // is deleted, not migrated — it covered the RGB8-legacy
  // per-decode scratch pool, which no longer exists on any platform (it was
  // already a declared SIZE_MAX skip on macOS/Metal). There is no
  // replacement coverage because there is no replacement feature.

  // R4 item 1: state the bound explicitly rather than leaving it to be
  // inferred. `slot_count` at a value that is not 4 is the AC-1a proof line.
  std::printf("[concurrent] slot_count=%zu physical_slots=%zu "
              "bodyHighWater=%zu\n",
              slots, dng_decode_physical_slot_count(), bodyHighWater);

  std::printf("SLOTS slots=%zu max_in_flight_body=%zu context_alias_events=%zu "
              "max_in_flight_pool=%zu max_in_flight_sampled=%zu "
              "arena_high_water_bytes=%zu\n",
              slots, bodyHighWater, bodyAliases, poolHighWater,
              maxObservedInFlight.load(),
              dng_decode_arena_high_water_bytes());

  std::printf("CONCURRENT threads=%d files=%zu repeat=%d warmup=%d "
              "failures=%d\n",
              threads, files.size(), repeat, warmupThread ? 1 : 0,
              failures.load());
  std::fflush(stdout);
  return failures.load() == 0 ? 0 : 1;
}
