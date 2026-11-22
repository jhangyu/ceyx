#pragma once

// Per-decode state container.
//
// Everything a decode mutates lives here, so two concurrent decodes share no
// object either one can name. This replaces the previous approach of guarding
// each shared static individually. That approach was
// rejected (an audit of this codebase missed three shared items; a design whose
// correctness depends on the inventory being complete is the wrong bet when the
// failure mode is wrong pixels).

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

class dng_host;

struct DecodeContext {
  // Occupancy flag owned by the DECODE, not by the pool.
  // Set on entry to the decode body and cleared on exit (DecodeBodyCensus in
  // dng_pipeline.cpp). It exists so the slot bound can be checked against
  // something outside the pool's own bookkeeping: `in_flight_ <= slots` is an
  // invariant of the pool's data structure and therefore unfalsifiable, but a
  // pool that handed ONE context to TWO callers would be caught here, because
  // the second caller would find this flag already true.
  std::atomic<bool> body_occupied{false};
};

// Fixed-size decode slot pool. Spec R7: without this, the in-flight decode
// count is whatever the FFI caller supplies (dng_ffi_api.cpp is a plain
// synchronous call with no admission control), so peak native memory is
// unbounded and the worst-case footprint cannot be stated. With it the
// footprint is N * per-slot scratch — a constant.
//
// It also supplies the in-flight count that bounds the nested area-task
// fan-out (spec R8): the process-wide single-flight mutex used to be the only
// thing keeping ConcurrentDngHost from spawning hardware_concurrency() threads
// per area task per decode.
class DecodeSlotPool {
 public:
  class Slot {
   public:
    Slot(DecodeSlotPool *owner, DecodeContext *ctx) : owner_(owner), ctx_(ctx) {}
    Slot(Slot &&o) noexcept : owner_(o.owner_), ctx_(o.ctx_) {
      o.owner_ = nullptr;
      o.ctx_ = nullptr;
    }
    Slot(const Slot &) = delete;
    Slot &operator=(const Slot &) = delete;
    Slot &operator=(Slot &&) = delete;
    ~Slot() {
      if (owner_) owner_->release(ctx_);
    }
    DecodeContext &context() { return *ctx_; }

   private:
    DecodeSlotPool *owner_;
    DecodeContext *ctx_;
  };

  explicit DecodeSlotPool(size_t slots) {
    if (slots < 1) slots = 1;
    target_ = slots;
    contexts_.reserve(slots);
    free_.reserve(slots);
    for (size_t i = 0; i < slots; ++i) {
      contexts_.push_back(std::make_unique<DecodeContext>());
      free_.push_back(contexts_.back().get());
    }
  }

  DecodeSlotPool(const DecodeSlotPool &) = delete;
  DecodeSlotPool &operator=(const DecodeSlotPool &) = delete;

  // Blocks while the CONFIGURED number of slots is in use. This is the
  // admission control.
  //
  // R4 item 1: the predicate reads target_ as well as the free list, so a
  // NARROWING takes effect for admission immediately even while surplus
  // contexts are still physically present. Without the in_flight_ < target_
  // term a narrowed pool would keep admitting from not-yet-reclaimed surplus
  // contexts, and the bound the gate asserts would be the OLD N for an
  // unbounded window. Running decodes are never pre-empted — they are
  // uncancellable — so narrowing only ever restricts NEW admissions.
  Slot acquire() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return !free_.empty() && in_flight_ < target_; });
    DecodeContext *ctx = free_.back();
    free_.pop_back();
    ++in_flight_;
    if (in_flight_ > high_water_in_flight_) high_water_in_flight_ = in_flight_;
    return Slot(this, ctx);
  }

  // Read once per area task, not cached: T changes as decodes start/finish.
  size_t in_flight() const {
    std::lock_guard<std::mutex> lock(mu_);
    return in_flight_;
  }
  size_t high_water_in_flight() const {
    std::lock_guard<std::mutex> lock(mu_);
    return high_water_in_flight_;
  }
  // R4 item 1. The configured N — what the host asked for. This is the number
  // every consumer should report and assert against, because it is what the
  // user actually selected.
  //
  // NOTE: this REPLACES the former `slot_count()`, which returned
  // `contexts_.size()` with no lock while every sibling accessor took one.
  // That was benign only while the pool was immutable; resize() mutates
  // contexts_, so leaving an unlocked reader would have been a data race
  // introduced by this very change. It was deleted rather than locked so no
  // caller can accidentally keep asking the container-size question.
  size_t configured_slots() const {
    std::lock_guard<std::mutex> lock(mu_);
    return target_;
  }

  // Contexts that physically exist right now. Differs from configured_slots()
  // only inside a narrowing window, while surplus contexts are still checked
  // out and therefore not yet destroyable.
  size_t physical_slots() const {
    std::lock_guard<std::mutex> lock(mu_);
    return contexts_.size();
  }

  // Live reconfiguration (ruling r-5: grow immediately, shrink lazily).
  //
  // GROW appends contexts at once and wakes EVERY waiter — notify_one would
  // widen the pool by N and release exactly one blocked caller, stranding the
  // rest behind a bound that no longer applies to them.
  //
  // SHRINK sets the admission bound at once (acquire()'s predicate reads
  // target_) and destroys surplus contexts only as they come back free. A
  // checked-out DecodeContext* is held raw by a live Slot and must never be
  // destroyed under it; contexts_ is a vector<unique_ptr>, so appending may
  // reallocate the smart pointers but never moves the pointees a Slot holds.
  void resize(size_t n) {
    if (n < 1) n = 1;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (n == target_) return;
      target_ = n;
      while (contexts_.size() < n) {
        contexts_.push_back(std::make_unique<DecodeContext>());
        free_.push_back(contexts_.back().get());
      }
      trim_free_surplus_locked();
    }
    cv_.notify_all();
  }

  // Idle-release the scratch of FREE contexts in
  // excess of `floor`, keeping the first `floor` entries of free_ warm.
  // Returns the scratch bytes released, for the funnel's byte figure.
  //
  // FLOOR SEMANTICS deliberately mirror
  // raw_persistent_device_arena_shrink_to_lane_floor (whose full contract lives
  // on its own declaration and is not restated here): floor == 0 is legal and
  // releases every free context; a call with fewer free contexts than the floor
  // is a NO-OP RETURNING 0, and that is SUCCESS, not failure.
  //
  // CHECKED-OUT CONTEXTS ARE SKIPPED ENTIRELY, not deferred. free_ is by
  // construction the set provably not checked out — the same eligibility rule
  // trim_free_surplus_locked() relies on. A context that was busy simply stays
  // warm until the next idle shrink.
  //
  // NEVER ERASES FROM contexts_. This changes no target_, admits nothing, and
  // is not a second lane-width policy; resize() remains the only width funnel.
  //
  // ponytail: a DecodeContext holds no scratch since the device Stage 2, so
  // this releases 0 bytes and only counts; the whole decommit step (FFI, Dart,
  // suite case) goes in one cut if the lead rules it out.
  size_t decommit_free_to_floor(size_t floor) {
    std::lock_guard<std::mutex> lock(mu_);
    if (free_.size() <= floor) return 0;  // degenerate case (D4): success.
    ++decommit_calls_;
    contexts_decommitted_ += free_.size() - floor;
    return 0;
  }

  // Process-wide totals since construction, in the same shape as the arena
  // side's shrink counters: they exist so a decommit that quietly did nothing
  // is distinguishable from one that had nothing to do.
  size_t decommit_calls() const {
    std::lock_guard<std::mutex> lock(mu_);
    return decommit_calls_;
  }
  size_t contexts_decommitted() const {
    std::lock_guard<std::mutex> lock(mu_);
    return contexts_decommitted_;
  }

 private:
  // Destroys free contexts while there are more contexts than the target.
  // Caller holds mu_. Only contexts sitting in free_ are eligible, which is
  // precisely the set provably not checked out.
  void trim_free_surplus_locked() {
    while (contexts_.size() > target_ && !free_.empty()) {
      DecodeContext *victim = free_.back();
      free_.pop_back();
      for (auto it = contexts_.begin(); it != contexts_.end(); ++it) {
        if (it->get() == victim) {
          contexts_.erase(it);
          break;
        }
      }
    }
  }

  void release(DecodeContext *ctx) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      free_.push_back(ctx);
      --in_flight_;
      // A narrowing that could not reclaim this context earlier reclaims it
      // now, at the only moment it is provably not in use.
      trim_free_surplus_locked();
    }
    // notify_all, not notify_one: with target_ in the wait predicate a waiter
    // can be woken for a condition it does not satisfy, and notify_one could
    // hand that single wakeup to exactly such a waiter and stall the rest.
    cv_.notify_all();
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::unique_ptr<DecodeContext>> contexts_;
  std::vector<DecodeContext *> free_;
  size_t in_flight_ = 0;
  size_t high_water_in_flight_ = 0;
  size_t target_ = 1;
  // Idle-decommit bookkeeping; guarded by mu_ like every other
  // counter here.
  size_t decommit_calls_ = 0;
  size_t contexts_decommitted_ = 0;
};

// Defined in dng_pipeline.cpp (function-local static, thread-safe init).
DecodeSlotPool &decodeSlotPool();

// Reaches the context from any dng_host the SDK hands to a bridge. Returns
// nullptr for a plain dng_host (the test_decode harness constructs one), and
// callers MUST handle that by falling back to their pre-existing behaviour.
// Defined in dng_pipeline.cpp, the one TU that already sees both types.
DecodeContext *dng_decode_context_for(dng_host &host);
