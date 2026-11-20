// test_concurrent_raw_decode_wrapped.cpp — under-load gate for decodes into
// GPU-visible pool slots (ceyx_pool_aligned_alloc). On a unified device the
// Stage4 kernel writes the slot itself, and halide_device_sync is the only wait
// before the slot is handed back: a missing wait yields correct output on an
// idle machine and torn frames only under concurrent load. On a discrete device
// (CEYX_GPU_MEMORY_MODEL=discrete) the same gate covers the device copy into
// the slot.
//
// PROCEDURE
//   Phase 1 (serial reference): decode every corpus file once on the main
//     thread into a plain heap buffer and keep the frame (its hash is
//     printed). These are the single-lane reference frames -- the slot
//     decodes must reproduce them bit-for-bit.
//   Phase 3 (concurrent): N threads (>= 4), each decoding every corpus file
//     `repeat` times into its OWN pool slot, comparing each output byte for
//     byte with the phase-1 reference frame. A missing/ineffective
//     halide_device_sync shows up here as a mismatch (a torn frame), not as
//     a crash -- so the frame comparison IS the fence test.
//
// ASSERTIONS (all mandatory)
//   (a) every concurrent decode succeeded and its bytes equal the
//       single-threaded reference for that file -- THE fence test;
//   (b) every concurrent decode took the same destination arm
//       (RawTimingDiagnostics.unified_memory_path_active: 1 = the kernel wrote
//       the slot), so (a) cannot pass on a mix of arms;
//   (c) on the in-place arm no device-to-host or device-to-device bytes moved
//       during phase 3 (ceyx_debug_gpu_transfer_counters).
//
//   Phase 4 (R4-T3, round-3 review finding S1 — THE ERROR-PATH fence test):
//     phase 3 only ever exercises SUCCESSFUL decodes, so it cannot see the
//     kernel-failure return. That return happens after halide_metal_run has
//     already COMMITTED a command buffer writing the slot; returning without
//     waiting lets the caller release or reuse the slot while the GPU still
//     writes it. raw_ffi_api.h's lifetime contract promises the call "does not
//     return until all GPU work against the buffer has completed", with no
//     error-path exception.
//
//     A genuine nonzero AOT result nearly always surfaces BEFORE submission,
//     so this window is not reachable by ordinary means — hence the
//     TEST-ONLY hook dngRenderStage4SetKernelFailureInjectionArmed(), which
//     makes an otherwise successful dispatch report failure at exactly that
//     post-submission position. N concurrent lanes each run one injected
//     decode into their own pool slot and, the instant the call
//     returns, (i) snapshot the destination and (ii) after a settling delay
//     compare it with the snapshot again.
//
//     ASSERTIONS (d) every injected decode returned an ERROR -- proves the
//     injection is actually armed, so (e)/(f) are not passing vacuously;
//     (e) in-place arm only: the snapshot taken immediately after the failing
//     return is byte-identical to the phase-1 reference -- i.e. the frame was already fully written at
//     return, which is only true if the GPU was retired before returning (an
//     unretired command buffer yields a torn/partial frame, exactly the
//     signature phase 3's fence mutation produced);
//     (f) the post-settling slot is byte-identical to the immediate snapshot -- no bytes
//     were written into the caller's pages AFTER the call returned, the
//     direct use-after-release signal.
//
// Usage:
//   test_concurrent_raw_decode_wrapped [--threads N] [--repeat R] [<raw_file>...]
// Defaults: N=4, R=2, raw_sample.arw + fuji_xt3.raf (one Bayer, one X-Trans).
// Exit 0 iff every assertion passed.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "ceyx_decode_into.h"
#include "gpu_transfer_counters.h"
#include "raw_ffi_api.h"
#include "raw_gpu_pipeline.h"
#include "test_report.h"

namespace {

using test_report::failures;
constexpr const char kReportPrefix[] = "ConcurrentRawDecodeWrapped";

void report(const char* name, bool ok, const char* detail) {
  test_report::report(kReportPrefix, name, ok, detail);
}

// FNV-1a 64, identical construction to test_concurrent_raw_decode.cpp, so
// hashes are directly comparable across the drivers.
uint64_t hash_bytes(const uint8_t* data, size_t byte_count) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < byte_count; ++i) {
    h ^= static_cast<uint64_t>(data[i]);
    h *= 1099511628211ull;
  }
  return h;
}

RawDevelopParams develop_params() {
  RawDevelopParams develop{};
  develop.exposure_ev = 0.0f;
  develop.tone_curve_strength = 1.0f;
  develop.output_space = kRawOutputColorSpaceSrgb;
  develop.max_output_long_edge = 0u;
  develop.auto_exposure_mode = kRawAutoExposureOff;
  return develop;
}

// A frame's bytes are compared with memcmp against the single-threaded
// reference frame (exact, and a fraction of the cost of hashing every frame);
// the FNV-1a hash is computed for the reference lines and for the report of a
// mismatching frame.
struct DecodeOutcome {
  bool ok = false;
  bool kernel_wrote_slot = false;
  bool matches_reference = false;
  uint64_t hash = 0;  // computed only when the frame does not match
  uint32_t width = 0;
  uint32_t height = 0;
};

// Probes the output size; 0 on failure.
size_t probe_output_bytes(const char* path) {
  uint32_t width = 0, height = 0;
  if (raw_pipeline_probe_output_size(path, 0u, &width, &height) != kRawSuccess) return 0;
  return static_cast<size_t>(width) * height * 4u;
}

// One decode into `destination` (capacity bytes), compared with `reference`.
DecodeOutcome decode_and_compare(const char* path, uint8_t* destination, size_t capacity,
                                 const std::vector<uint8_t>& reference) {
  DecodeOutcome outcome;
  RawPipelineResult result{};
  const RawErrorCode rc =
      raw_pipeline_decode_file_into(path, develop_params(), destination, capacity, result);
  if (rc != kRawSuccess || result.rgba_ptr == nullptr) return outcome;
  outcome.width = result.width;
  outcome.height = result.height;
  outcome.kernel_wrote_slot = result.timing.unified_memory_path_active == 1u;
  const size_t frame_bytes = static_cast<size_t>(result.width) * result.height * 4u;
  outcome.matches_reference =
      frame_bytes == reference.size() &&
      std::memcmp(destination, reference.data(), frame_bytes) == 0;
  if (!outcome.matches_reference) outcome.hash = hash_bytes(destination, frame_bytes);
  outcome.ok = true;
  return outcome;
}

// Phase 1 reference: plain heap memory, which is not a pool slot. On success
// `frame` holds exactly the decoded bytes.
DecodeOutcome decode_reference(const char* path, std::vector<uint8_t>& frame) {
  DecodeOutcome outcome;
  const size_t capacity = probe_output_bytes(path);
  if (capacity == 0) return outcome;
  frame.assign(capacity, 0u);
  RawPipelineResult result{};
  const RawErrorCode rc =
      raw_pipeline_decode_file_into(path, develop_params(), frame.data(), frame.size(), result);
  if (rc != kRawSuccess || result.rgba_ptr == nullptr) return outcome;
  outcome.width = result.width;
  outcome.height = result.height;
  frame.resize(static_cast<size_t>(result.width) * result.height * 4u);
  outcome.hash = hash_bytes(frame.data(), frame.size());
  outcome.ok = true;
  return outcome;
}

// Phase 3: a pool slot, the production destination.
DecodeOutcome decode_into_slot_and_compare(const char* path,
                                           const std::vector<uint8_t>& reference) {
  const size_t capacity = probe_output_bytes(path);
  if (capacity == 0) return DecodeOutcome{};
  uint8_t* const slot = static_cast<uint8_t*>(ceyx_pool_aligned_alloc(capacity));
  if (slot == nullptr) return DecodeOutcome{};
  const DecodeOutcome outcome = decode_and_compare(path, slot, capacity, reference);
  ceyx_pool_aligned_free(slot);
  return outcome;
}

// R4-T3 (S1): declared locally rather than by including dng_render_params.h,
// which pulls in the Adobe DNG SDK headers this driver has no include path
// for. The authoritative declaration lives at native/include/
// dng_render_params.h; it is extern "C" with an `int` parameter precisely so
// this mirror cannot silently diverge in mangling or ABI.
extern "C" void dngRenderStage4SetKernelFailureInjectionArmed(int armed);
extern "C" int dngRenderStage4KernelFailureInjectionIsArmed();

struct InjectedFailureOutcome {
  bool setup_ok = false;
  bool decode_returned_error = false;
  bool snapshot_matches_reference = false;
  bool no_bytes_written_after_return = false;
  uint64_t snapshot_hash = 0;  // computed only when a comparison fails
  uint64_t settled_hash = 0;   // computed only when a comparison fails
};

// One slot decode with the post-submission kernel failure ARMED.
InjectedFailureOutcome decode_with_injected_kernel_failure(
    const char* path, const std::vector<uint8_t>& reference) {
  InjectedFailureOutcome outcome;
  const size_t pixel_bytes = probe_output_bytes(path);
  if (pixel_bytes == 0) return outcome;
  uint8_t* const slot = static_cast<uint8_t*>(ceyx_pool_aligned_alloc(pixel_bytes));
  if (slot == nullptr) return outcome;
  // Allocated BEFORE the decode so the snapshot after it is a bare memcpy --
  // an allocation there would widen the post-return window this phase is
  // trying to measure.
  std::vector<uint8_t> snapshot(pixel_bytes, 0u);
  outcome.setup_ok = true;

  RawPipelineResult result{};
  const RawErrorCode rc =
      raw_pipeline_decode_file_into(path, develop_params(), slot, pixel_bytes, result);
  // The instant the call returns: per the FFI lifetime contract there is now
  // no GPU work outstanding against these pages, error or not.
  std::memcpy(snapshot.data(), slot, pixel_bytes);

  outcome.decode_returned_error = (rc != kRawSuccess);
  outcome.snapshot_matches_reference =
      pixel_bytes == reference.size() &&
      std::memcmp(snapshot.data(), reference.data(), pixel_bytes) == 0;

  // Settling window: generous relative to a single Stage4 dispatch, so a
  // command buffer that was still in flight at return has certainly landed by
  // now. If the slot changed during it, the GPU wrote pages the caller
  // already owns again -- the use-after-release itself, not a proxy for it.
  // Recorded exception to the no-fixed-wait test rule: user ruling R5 2026-10-24, TEST_SUITE_90S_CONTRACT.md.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  outcome.no_bytes_written_after_return =
      std::memcmp(slot, snapshot.data(), pixel_bytes) == 0;
  if (!outcome.snapshot_matches_reference || !outcome.no_bytes_written_after_return) {
    outcome.snapshot_hash = hash_bytes(snapshot.data(), pixel_bytes);
    outcome.settled_hash = hash_bytes(slot, pixel_bytes);
  }

  ceyx_pool_aligned_free(slot);
  return outcome;
}

// Device-to-host plus device-to-device bytes since the last reset.
uint64_t device_readback_bytes() {
  uint64_t bytes[4] = {}, counts[4] = {};
  ceyx_debug_gpu_transfer_counters(bytes, counts);
  return bytes[static_cast<int>(ceyx::GpuTransferKind::kDeviceToHost)] +
         bytes[static_cast<int>(ceyx::GpuTransferKind::kDeviceToDevice)];
}

}  // namespace

int main(int argc, char** argv) {
  // Halide #8497: release the GPU while the driver is alive, not in the DLL-unload destructor.
  std::atexit(ceyx_native_release_gpu);
  int thread_count = 4;
  int repeat = 2;
  std::vector<std::string> corpus;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--threads" && i + 1 < argc) {
      thread_count = std::atoi(argv[++i]);
    } else if (argument == "--repeat" && i + 1 < argc) {
      repeat = std::atoi(argv[++i]);
    } else {
      corpus.push_back(argument);
    }
  }
  if (corpus.empty()) {
    corpus = {
        "image_samples/raw_sample.arw",
        "image_samples/raw_corpus/fuji_xt3.raf",
    };
  }
  // Same floor as test_concurrent_raw_decode.cpp, same reason: fewer than 4
  // lanes does not meaningfully exercise concurrent-fence behaviour.
  if (thread_count < 4) {
    std::printf(
        "[ConcurrentRawDecodeWrapped] threads=%d refused: this gate "
        "requires at least 4 concurrent lanes\n",
        thread_count);
    return 2;
  }
  if (repeat < 1) return 2;
  std::printf("[ConcurrentRawDecodeWrapped] threads=%d repeat=%d files=%zu\n",
              thread_count, repeat, corpus.size());

  // Phase 1: single-lane reference.
  std::vector<uint64_t> reference_hashes(corpus.size(), 0);
  std::vector<std::vector<uint8_t>> reference_frames(corpus.size());
  bool reference_ok = true;
  for (size_t i = 0; i < corpus.size(); ++i) {
    const DecodeOutcome outcome = decode_reference(corpus[i].c_str(), reference_frames[i]);
    if (!outcome.ok) {
      std::printf("[ConcurrentRawDecodeWrapped] reference decode FAILED (%s)\n",
                  corpus[i].c_str());
      reference_ok = false;
      continue;
    }
    reference_hashes[i] = outcome.hash;
    std::printf(
        "[ConcurrentRawDecodeWrapped] reference corpus[%zu]=%s %ux%u "
        "hash=%016llx\n",
        i, corpus[i].c_str(), outcome.width, outcome.height,
        (unsigned long long)outcome.hash);
  }
  CHECK("reference_decodes_ok", reference_ok,
        "every corpus file must decode single-threaded before the "
        "concurrent slot hashes mean anything");
  if (!reference_ok) {
    std::printf("[ConcurrentRawDecodeWrapped] TOTAL failures=%d\n", failures);
    return 1;
  }

  // Phase 3: N concurrent lanes, every decode into a pool slot.
  ceyx_debug_gpu_transfer_counters_reset();
  std::atomic<int> decode_failures{0};
  std::atomic<int> hash_mismatches{0};
  std::atomic<int> successful_decodes{0};
  std::atomic<int> in_place_decodes{0};
  // One pass = every lane decodes every file once, joined before the next
  // pass, so each pass is its own timed check (the whole run exceeds 1 s).
  for (int pass = 0; pass < repeat; ++pass) {
  const int successes_before_pass = successful_decodes.load();
  const int failures_before_pass = decode_failures.load();
  std::vector<std::thread> workers;
  workers.reserve(static_cast<size_t>(thread_count));
  for (int t = 0; t < thread_count; ++t) {
    workers.emplace_back([&, t]() {
      {
        for (size_t i = 0; i < corpus.size(); ++i) {
          // Staggered start: lanes working on DIFFERENT frames at the same
          // instant make a cross-lane fence/ordering defect show up as a wrong
          // hash rather than being hidden by lockstep identical writes.
          const size_t index = (i + static_cast<size_t>(t)) % corpus.size();
          const DecodeOutcome outcome = decode_into_slot_and_compare(
              corpus[index].c_str(), reference_frames[index]);
          if (!outcome.ok) {
            std::printf(
                "[ConcurrentRawDecodeWrapped] thread %d pass %d decode "
                "FAILED (%s)\n",
                t, pass, corpus[index].c_str());
            decode_failures.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          successful_decodes.fetch_add(1, std::memory_order_relaxed);
          if (outcome.kernel_wrote_slot) {
            in_place_decodes.fetch_add(1, std::memory_order_relaxed);
          }
          if (!outcome.matches_reference) {
            std::printf(
                "[ConcurrentRawDecodeWrapped] thread %d pass %d HASH "
                "MISMATCH (%s) got=%016llx want=%016llx -- a torn frame is "
                "exactly what a missing/ineffective halide_device_sync "
                "produces under load\n",
                t, pass, corpus[index].c_str(),
                (unsigned long long)outcome.hash,
                (unsigned long long)reference_hashes[index]);
            hash_mismatches.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
  }
  for (auto& worker : workers) worker.join();
  char pass_name[64];
  std::snprintf(pass_name, sizeof(pass_name), "concurrent_pass_%d_slot_decodes_succeeded", pass);
  CHECK(pass_name,
        decode_failures.load() == failures_before_pass &&
            successful_decodes.load() - successes_before_pass ==
                thread_count * static_cast<int>(corpus.size()),
        "every lane's slot decode in this pass must succeed");
  }

  const uint64_t readback_bytes = device_readback_bytes();
  const int expected_decodes =
      thread_count * repeat * static_cast<int>(corpus.size());
  const bool in_place_arm = in_place_decodes.load() > 0;
  std::printf(
      "[ConcurrentRawDecodeWrapped] arm=%s in_place_decodes=%d "
      "successful_decodes=%d expected_decodes=%d readback_bytes=%llu\n",
      in_place_arm ? "in-place" : "device-copy", in_place_decodes.load(),
      successful_decodes.load(), expected_decodes,
      (unsigned long long)readback_bytes);

  CHECK("all_concurrent_slot_decodes_succeeded",
        decode_failures.load() == 0 &&
            successful_decodes.load() == expected_decodes,
        "every dispatched slot decode must succeed");
  char fence_detail[192];
  std::snprintf(fence_detail, sizeof(fence_detail),
               "THE fence test: a missing/ineffective halide_device_sync "
               "under concurrent load produces torn frames here, not a "
               "crash; observed: hash_mismatches=%d successful_decodes=%d",
               hash_mismatches.load(), successful_decodes.load());
  CHECK("concurrent_slot_hashes_match_single_threaded_reference",
        hash_mismatches.load() == 0, fence_detail);
  CHECK("every_decode_took_one_destination_arm",
        in_place_decodes.load() == 0 ||
            in_place_decodes.load() == successful_decodes.load(),
        "all slot decodes in one process must take the same destination arm");
  CHECK("in_place_arm_moves_no_readback_bytes",
        !in_place_arm || readback_bytes == 0,
        "when the kernel writes the slot, no device-to-host or "
        "device-to-device copy may run");

  // Phase 4 (R4-T3 / S1): the ERROR-path fence test. See the header comment.
  std::printf(
      "[ConcurrentRawDecodeWrapped] phase 4: injecting post-submission Stage4 "
      "kernel failures (S1)\n");
  dngRenderStage4SetKernelFailureInjectionArmed(1);
  CHECK("kernel_failure_injection_armed",
        dngRenderStage4KernelFailureInjectionIsArmed() == 1,
        "the test-only hook must report armed, otherwise every phase-4 "
        "assertion below would pass on ordinary successful decodes");

  std::atomic<int> injected_setup_failures{0};
  std::atomic<int> injected_decodes_that_did_not_error{0};
  std::atomic<int> injected_torn_frames{0};
  std::atomic<int> injected_late_writes{0};
  std::atomic<int> injected_decodes{0};
  std::vector<std::thread> injection_workers;
  injection_workers.reserve(static_cast<size_t>(thread_count));
  for (int t = 0; t < thread_count; ++t) {
    injection_workers.emplace_back([&, t]() {
      for (size_t i = 0; i < corpus.size(); ++i) {
        const size_t index = (i + static_cast<size_t>(t)) % corpus.size();
        const InjectedFailureOutcome outcome =
            decode_with_injected_kernel_failure(corpus[index].c_str(),
                                                reference_frames[index]);
        if (!outcome.setup_ok) {
          injected_setup_failures.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        injected_decodes.fetch_add(1, std::memory_order_relaxed);
        if (!outcome.decode_returned_error) {
          injected_decodes_that_did_not_error.fetch_add(
              1, std::memory_order_relaxed);
        }
        // Only the in-place arm writes the slot from the kernel; on the
        // device-copy arm a failed kernel never reaches the copy.
        if (in_place_arm && !outcome.snapshot_matches_reference) {
          std::printf(
              "[ConcurrentRawDecodeWrapped] thread %d S1 TORN FRAME AT ERROR "
              "RETURN (%s) got=%016llx want=%016llx -- the slot was not fully "
              "written when the failing call returned, i.e. GPU work was "
              "still outstanding against it\n",
              t, corpus[index].c_str(),
              (unsigned long long)outcome.snapshot_hash,
              (unsigned long long)reference_hashes[index]);
          injected_torn_frames.fetch_add(1, std::memory_order_relaxed);
        }
        if (!outcome.no_bytes_written_after_return) {
          std::printf(
              "[ConcurrentRawDecodeWrapped] thread %d S1 USE-AFTER-RETURN "
              "WRITE (%s) snapshot=%016llx settled=%016llx -- the GPU wrote "
              "the slot AFTER the failing call returned\n",
              t, corpus[index].c_str(),
              (unsigned long long)outcome.snapshot_hash,
              (unsigned long long)outcome.settled_hash);
          injected_late_writes.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& worker : injection_workers) worker.join();
  dngRenderStage4SetKernelFailureInjectionArmed(0);

  std::printf(
      "[ConcurrentRawDecodeWrapped] phase 4 totals: injected_decodes=%d "
      "not_errored=%d torn_frames=%d late_writes=%d setup_failures=%d\n",
      injected_decodes.load(), injected_decodes_that_did_not_error.load(),
      injected_torn_frames.load(), injected_late_writes.load(),
      injected_setup_failures.load());

  CHECK("injected_failure_decodes_ran", injected_setup_failures.load() == 0 &&
            injected_decodes.load() ==
                thread_count * static_cast<int>(corpus.size()),
        "every phase-4 lane must have reached the decode call");
  CHECK("injected_kernel_failure_surfaced_as_error",
        injected_decodes.load() > 0 &&
            injected_decodes_that_did_not_error.load() == 0,
        "the injected post-submission failure must be reported as an error by "
        "the FFI -- if any decode reported success the injection did not take "
        "effect and the two assertions below prove nothing");
  CHECK("error_return_frame_is_complete_S1",
        injected_torn_frames.load() == 0,
        "S1: an in-place decode that fails AFTER submission must still retire "
        "the GPU before returning; a torn frame here means the error path "
        "returned with work in flight");
  CHECK("no_gpu_writes_after_error_return_S1",
        injected_late_writes.load() == 0,
        "S1: nothing may be written into the slot after the failing call "
        "returns -- the caller is free to release it at that instant");

  return test_report::finish(kReportPrefix);
}
