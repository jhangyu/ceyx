// test_dng_slot_decommit.cpp — idle release of DNG decode contexts, cases D0..D8.
//
// No DNG corpus is needed: DecodeSlotPool is constructed directly and each
// context's scratch is filled by hand. That covers the structural claims (the
// floor is respected, a checked-out context is never touched, the counters
// move, the idle funnel reaches the pool) and is NOT evidence of any DNG decode
// saving.
//
// Every pool here is local and small except D8, which builds the process-wide
// pool on purpose and therefore runs last.

#include <cstdint>
#include <cstdio>
#include <vector>

#include "decode_context.h"
#include "dng_pipeline.h"  // the guard pair and the non-publishing accessor
#include "raw_ffi_api.h"   // the idle funnel and the slot residency probe
#include "test_report.h"

namespace {

using test_report::failures;
constexpr const char kReportPrefix[] = "DngSlotDecommit";

constexpr size_t kScratchElements = 1024;
constexpr size_t kScratchBytes = kScratchElements * sizeof(uint16_t);

void report(const char* name, bool ok, const char* detail) {
  test_report::report(kReportPrefix, name, ok, detail);
}

// Returns the contexts of an `n`-slot pool after every slot was acquired,
// given scratch capacity and handed back (all contexts are in the free list).
std::vector<DecodeContext*> driveAllContexts(DecodeSlotPool& pool, size_t n) {
  std::vector<DecodeContext*> contexts;
  std::vector<DecodeSlotPool::Slot> slots;
  for (size_t i = 0; i < n; ++i) slots.push_back(pool.acquire());
  for (auto& slot : slots) {
    contexts.push_back(&slot.context());
    slot.context().handoff.poly3_scratch.assign(kScratchElements, 7);
  }
  return contexts;  // slots destruct here: every context returns to free_
}

size_t countEmptied(const std::vector<DecodeContext*>& contexts) {
  size_t emptied = 0;
  for (auto* context : contexts) {
    if (context->handoff.poly3_scratch.capacity() == 0) ++emptied;
  }
  return emptied;
}

}  // namespace

int main() {
  // D0 — the idle funnel and its probe answer without constructing the
  // process-wide pool. Must run FIRST, before D8 builds it.
  {
    uint64_t calls = 1, contexts_done = 1, physical = 1;
    const int32_t probe_rc =
        ceyx_debug_dng_slot_residency_counters(&calls, &contexts_done, &physical);
    ceyx_native_idle_shrink(2, nullptr, nullptr, 0);
    CHECK("D0_probe_answers_without_constructing_the_pool",
          probe_rc == 0 && physical == 0 && calls == 0 && contexts_done == 0 &&
              !dng_decode_slot_pool_exists(),
          "on a process that has never decoded a DNG the probe must report "
          "zeros and the funnel must not build the pool");
  }

  // D1/D2 — floor semantics: exactly `floor` contexts stay warm, the rest
  // lose their scratch capacity (swap idiom, not clear()), bytes are reported
  // and the counters move.
  {
    DecodeSlotPool pool(4);
    const std::vector<DecodeContext*> contexts = driveAllContexts(pool, 4);
    const size_t released = pool.decommit_free_to_floor(2);
    CHECK("D2_floor_keeps_exactly_two_warm", countEmptied(contexts) == 2,
          "decommit_free_to_floor(2) on a 4-context pool must empty exactly "
          "the two in excess of the floor");
    CHECK("D2_released_bytes_are_reported", released == 2 * kScratchBytes,
          "the byte figure must equal the scratch capacity actually returned");
    CHECK("D2_counters_move",
          pool.decommit_calls() == 1 && pool.contexts_decommitted() == 2,
          "one decommit call touching two contexts");

    // Floor 0 is legal and releases everything that is free.
    pool.decommit_free_to_floor(0);
    CHECK("D3_floor_zero_releases_every_free_context",
          countEmptied(contexts) == 4 && pool.contexts_decommitted() == 6,
          "floor 0 must empty the two contexts the first call kept warm (2 + 4 touched)");
  }

  // D4 — fewer free contexts than the floor is a successful no-op.
  {
    DecodeSlotPool pool(2);
    const std::vector<DecodeContext*> contexts = driveAllContexts(pool, 2);
    const size_t released = pool.decommit_free_to_floor(3);
    CHECK("D4_degenerate_floor_is_a_successful_no_op",
          released == 0 && countEmptied(contexts) == 0 &&
              pool.contexts_decommitted() == 0,
          "pool of 2 with floor 3 touches nothing and returns 0");
  }

  // D5 — a checked-out context is never released (use-after-free hazard:
  // release_idle_state() frees device memory).
  {
    DecodeSlotPool pool(2);
    DecodeSlotPool::Slot keep = pool.acquire();
    keep.context().handoff.poly3_scratch.assign(kScratchElements, 5);
    pool.decommit_free_to_floor(0);
    CHECK("D5_checked_out_context_is_untouched",
          keep.context().handoff.poly3_scratch.capacity() >= kScratchElements &&
              pool.contexts_decommitted() == 1,
          "a context held by a live Slot must be skipped, only the free one "
          "may be released");
  }

  // D6 — device scratch is never kept warm at idle, even on a floor context.
  {
    DecodeSlotPool pool(2);
    std::vector<DecodeContext*> contexts;
    {
      std::vector<DecodeSlotPool::Slot> slots;
      for (int i = 0; i < 2; ++i) slots.push_back(pool.acquire());
      for (auto& slot : slots) {
        contexts.push_back(&slot.context());
        slot.context().stage2_device_dst =
            Halide::Runtime::Buffer<uint16_t>(64, 64);
        slot.context().stage2_dst_w = 64;
        slot.context().stage2_dst_h = 64;
      }
    }
    pool.decommit_free_to_floor(2);
    CHECK("D6_floor_contexts_release_device_scratch",
          contexts[0]->stage2_device_dst.data() == nullptr &&
              contexts[1]->stage2_device_dst.data() == nullptr &&
              contexts[0]->stage2_dst_w == 0 && contexts[1]->stage2_dst_w == 0,
          "floor 2 with 2 free contexts: device scratch released");
  }

  // D8 — guard discrimination. MUST RUN LAST: it builds the process-wide pool
  // through dng_decode_in_flight_count(), which does NOT publish the slot
  // count, exactly like the real decode path. The published count would read 0
  // (and skip the DNG half forever); the construction-tracking predicate must
  // read true, and the funnel must reach decommit_free_to_floor.
  {
    const bool existed_before = dng_decode_slot_pool_exists();
    dng_decode_in_flight_count();
    const size_t published_after = dng_decode_published_slot_count_raw();
    const bool exists_after = dng_decode_slot_pool_exists();

    uint64_t calls_before = 0, contexts_before = 0, physical_after = 0;
    ceyx_debug_dng_slot_residency_counters(&calls_before, &contexts_before,
                                           &physical_after);
    ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
    uint64_t calls_after = 0, contexts_after = 0;
    ceyx_debug_dng_slot_residency_counters(&calls_after, &contexts_after,
                                           nullptr);

    CHECK("D8_pool_was_cold_until_this_case", !existed_before,
          "D0's premise must still have held");
    CHECK("D8_published_count_would_have_skipped_the_dng_half",
          published_after == 0,
          "the pool is built through a non-publishing path, as the decode "
          "path builds it");
    CHECK("D8_construction_tracking_predicate_fires",
          exists_after && physical_after > 0,
          "construction tracking must see the pool the published count cannot");
    CHECK("D8_dng_half_actually_ran",
          calls_after > calls_before && contexts_after > contexts_before,
          "the funnel must have reached decommit_free_to_floor and touched "
          "contexts");
  }

  return test_report::finish(kReportPrefix);
}
