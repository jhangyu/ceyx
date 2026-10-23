// test_raw_diagnostics_freshness.cpp — decode-into diagnostics gate.
//
// Bug: ceyx_decode_into_buffer's generic-RAW arm (ceyx_decode_into_ffi.cpp)
// called raw_pipeline_decode_file_into and filled DngResult::decode_ms/
// process_ms from its RawPipelineResult, but never wrote that result into the
// thread-local state raw_last_diagnostics()/raw_last_color_diagnostics() read
// -- only the legacy allocating RAW C ABI entry (raw_ffi_api.cpp) did that.
// So after a decode-into call, those two legacy queries kept describing
// whichever legacy-entry call had last run on the thread (or "no decode has
// run" if none ever had): stale by construction, not merely by timing.
// That legacy entry has since been DELETED, so raw_record_decode_into_diagnostics
// is now the sole writer of that thread-local state -- which makes this test's
// freshness property load-bearing rather than merely corrective.
//
// Fix: raw_ffi_api.cpp now exposes raw_record_decode_into_diagnostics(),
// which ceyx_decode_into_ffi.cpp calls with its own out.diag/out.color_diag
// right after raw_pipeline_decode_file_into returns (success or failure,
// mirroring the deleted legacy entry's own unconditional write).
//
// This test proves freshness, not just presence: it asserts raw_last_
// diagnostics() reports NOTHING before any call is made on this (fresh,
// case-private) thread, then that the SOLE decode-into call this test makes is
// what populates it -- by requiring the reported raw_unpack_ms to equal this
// exact call's own DngResult::decode_ms, a real measured duration that no
// leftover/stale write could coincidentally reproduce.
//
// Usage: ceyx_decode_tests --case test_raw_diagnostics_freshness <generic-raw-sample>
// The sample MUST be a generic-RAW file (e.g. a Bayer .ARW) that takes the
// generic-RAW route -- a .dng has no legacy RAW diagnostics
// channel at all (raw_last_diagnostics is RAW-route-only by design), so it
// cannot exercise what this test checks.
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "ceyx_decode_into.h"
#include "dng_ffi_api.h"
#include "raw_ffi_api.h"
#include "raw_pipeline_contract.h"  // full RawDecodeDiagnostics definition

static int g_failures = 0;
#define CHECK(cond, ...)                                          \
  do {                                                            \
    if (!(cond)) {                                                \
      std::fprintf(stderr, "[FAIL] %s:%d: ", __FILE__, __LINE__); \
      std::fprintf(stderr, __VA_ARGS__);                          \
      std::fprintf(stderr, "\n");                                 \
      ++g_failures;                                                \
    }                                                              \
  } while (0)

static int freshnessOnThisThread(int argc, char **argv) {
  if (argc < 2) {
    // A GAP is a failure, not a note -- an invocation with no sample must not
    // report RC=0 (same rule test_ceyx_decode_into.cpp's main() follows).
    std::fprintf(stderr,
                  "[GAP] no generic-RAW sample given. REPORT THIS.\n");
    return 1;
  }
  const char *path = argv[1];

  RawDecodeDiagnostics before{};
  CHECK(raw_last_diagnostics(&before) == -1,
        "raw_last_diagnostics reported a decode before any FFI call was "
        "made on this thread -- test precondition violated, cannot prove "
        "freshness");

  int32_t w = 0, h = 0;
  const int32_t probe_rc = ceyx_probe_output_size(path, 0, &w, &h);
  CHECK(probe_rc == 0 && w > 0 && h > 0, "probe failed rc=%d for %s",
        probe_rc, path);
  if (probe_rc != 0 || w <= 0 || h <= 0) {
    std::fprintf(stderr, "%s: %d failure(s)\n", argv[0], g_failures);
    return 1;
  }

  const size_t need = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
  std::vector<uint8_t> buf(need);
  DngResult *result = ceyx_decode_into_buffer(path, 0, buf.data(), need);
  CHECK(result != nullptr, "ceyx_decode_into_buffer returned null");
  if (!result) {
    std::fprintf(stderr, "%s: %d failure(s)\n", argv[0], g_failures);
    return 1;
  }
  CHECK(result->error_code == 0, "decode-into failed, error_code=%d",
        result->error_code);

  RawDecodeDiagnostics diag{};
  const int32_t diag_rc = raw_last_diagnostics(&diag);
  CHECK(diag_rc == 0,
        "raw_last_diagnostics returned %d after a decode-into call -- the "
        "decode-into path did not record diagnostics (the pre-fix defect)",
        diag_rc);

  // The discriminating assertion (see file header): raw_unpack_ms is a real
  // measured duration unique to THIS call. `before` already proved nothing
  // had been recorded prior to it, so this equality can only hold if this
  // exact decode-into call is what wrote it.
  if (diag_rc == 0) {
    CHECK(diag.raw_unpack_ms == result->decode_ms,
          "raw_last_diagnostics().raw_unpack_ms (%f) does not match this "
          "call's own DngResult.decode_ms (%f) -- diagnostics are stale or "
          "attributable to a different call",
          diag.raw_unpack_ms, result->decode_ms);
  }

  dng_free_result(result);

  // Round-4 parking-lot P-5 follow-up (raw_ffi_api.cpp): struct_size is a
  // caller-supplied INPUT to raw_last_timing_diagnostics, not an
  // output-only field. A caller that forgets to set it passes 0, which
  // must be rejected outright rather than silently producing copy_bytes
  // == 0 (an all-zero struct returned with RC == 0). Must run AFTER a
  // decode has populated g_have_timing_diagnostics -- otherwise the
  // pre-existing "no decode has run yet" guard (line ~79 of raw_ffi_api.cpp)
  // returns -1 unconditionally regardless of struct_size, masking whether
  // the struct_size guard itself does anything.
  RawTimingDiagnostics zero_struct_size_probe{};
  zero_struct_size_probe.struct_size = 0;
  const int32_t zero_rc = raw_last_timing_diagnostics(&zero_struct_size_probe);
  CHECK(zero_rc == -1,
        "raw_last_timing_diagnostics(struct_size=0) returned %d after a "
        "real decode had populated timing diagnostics, expected -1 -- the "
        "struct_size==0 runtime guard (P-5 follow-up) is missing or not "
        "rejecting the invalid input",
        zero_rc);
  CHECK(zero_struct_size_probe.host_copy_ms == 0.0,
        "raw_last_timing_diagnostics(struct_size=0) wrote into the caller "
        "struct despite rejecting the call -- host_copy_ms=%f, expected "
        "untouched (0.0 from zero-init)",
        zero_struct_size_probe.host_copy_ms);

  std::fprintf(stderr, "%s: %d failure(s)\n", argv[0], g_failures);
  return g_failures == 0 ? 0 : 1;
}

// The precondition "nothing recorded on this thread yet" holds only on a
// thread no other case has decoded on, so the case runs on a thread of its own.
int test_raw_diagnostics_freshness_main(int argc, char **argv) {
  int rc = 1;
  std::thread fresh([&] { rc = freshnessOnThisThread(argc, argv); });
  fresh.join();
  return rc;
}
