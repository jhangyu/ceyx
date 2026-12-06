import 'dart:async';
import 'dart:ffi';

import 'package:ceyx/ceyx.dart';
import 'package:ffi/ffi.dart' show calloc;
import 'package:flutter_test/flutter_test.dart';

import 'decode_pool_test.dart' show fakePoolWorker;
import 'support/held_jobs.dart';

/// AC-S2 — `CeyxDecodePool.isQuiescent` and its notification seam.
///
/// WHAT IS BEING PROVED, and why each case exists rather than "it returns the
/// right bool": the idle buffer-pool shrink frees memory on the strength of
/// this predicate alone. A FALSE POSITIVE (claiming quiescence while a worker
/// isolate can still write into a borrowed buffer, or while an owner still
/// holds one) frees memory that is being written — a corrupted frame, not a
/// slow one. Every case below therefore pins a state in which a NAIVE
/// predicate (`queuedCount == 0 && inFlightCount == 0`) would wrongly say
/// "quiescent", and asserts this one says false.
///
/// The whole suite runs with the `fakePoolWorker` wire-protocol fake — no
/// dylib, no corpus, no timing luck. `hold:` paths keep a job in flight until
/// the test releases it.
void main() {
  final freedAddresses = <int>[];

  setUp(() {
    freedAddresses.clear();
    // Fake decode payloads are real `calloc` allocations; without this seam
    // the pool would try to open a dylib to free them.
    CeyxDecodePool.debugNativeFree = (int address) {
      freedAddresses.add(address);
      calloc.free(Pointer<Uint8>.fromAddress(address));
    };
  });

  tearDown(() {
    CeyxDecodePool.debugNativeFree = null;
    // D2 (budget-decouple ruling): `nativeBufferPool` is non-nullable now,
    // defaulting to `CeyxNativeBufferPool.shared` -- restore that default
    // rather than null, matching the idiom every sibling test file already
    // uses (decode_pool_test.dart:1342, native_buffer_pool_test.dart,
    // pool_probe_ceiling_test.dart, sequential_decode_wedge_regression_test.dart).
    CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool.shared;
    CeyxDecodePool.debugLibraryLoads = null;
  });

  test(
    'AC-S2/Q2 (RACE CASE): isQuiescent is false SYNCHRONOUSLY on submit — '
    'before the future returns and before the job reaches the queue',
    () async {
      // Fresh isolated pool (see Q1's comment): the race being pinned is
      // purely job-bookkeeping timing, not buffer-pool state, and a fresh
      // pool starts with nothing outstanding either way.
      CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool(maxBuffers: 4);
      final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
      addTearDown(pool.dispose);

      expect(pool.isQuiescent, isTrue, reason: 'precondition');

      // NOT awaited: the assertion below runs in the SAME turn as the submit,
      // which is the exact window a queue-depth-only predicate misses (the
      // job is in `_byKey` and nowhere else while `_prepareAndEnqueue`
      // awaits its size probe — and it may already hold a buffer by then).
      final inFlight = pool.submit(CeyxPoolJobType.probe, 'sample.dng');

      expect(
        pool.isQuiescent,
        isFalse,
        reason:
            'admitted work must defeat quiescence in the same turn it is '
            'admitted; anything later is a window in which the shrink can '
            'free a buffer the decode is about to be handed',
      );

      await inFlight;
      await _settle();

      expect(
        pool.isQuiescent,
        isTrue,
        reason: 'the job completed and released everything it held',
      );
    },
  );

  test(
    'AC-S2/Q3: a job QUEUED BUT NOT STARTED (no idle worker) is not quiescent',
    () async {
      // Fresh isolated pool (see Q1's comment) -- this case pins queue-depth
      // bookkeeping, not buffer-pool state.
      CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool(maxBuffers: 4);
      // width 1 => exactly one worker => the second submit must wait in
      // `_queue` with no worker holding it and no requestId assigned.
      final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
      addTearDown(pool.dispose);

      final gate = HeldJobGate();
      addTearDown(gate.close);
      final first = pool.submit(CeyxPoolJobType.probe, '${heldJobPrefix}a.dng');
      final second = pool.submit(CeyxPoolJobType.probe, 'b.dng');

      // The first is on the only worker, so the second is genuinely parked in
      // the queue rather than merely un-dispatched.
      await gate.reached('${heldJobPrefix}a.dng');
      expect(pool.queuedCount, 1, reason: 'precondition: the second is queued');
      expect(
        pool.queuedCount + pool.inFlightCount,
        greaterThan(0),
        reason: 'precondition: work is outstanding',
      );
      expect(pool.isQuiescent, isFalse);

      gate.release('${heldJobPrefix}a.dng');
      await Future.wait([first, second]);
      await _settle();
      expect(pool.isQuiescent, isTrue);
    },
  );

  test('AC-S2/Q4: a CHECKED-OUT BUFFER does not defeat quiescence — no decode '
      'writes into it, and the shrink frees idle-list buffers only', () async {
    // On success the decode pool deliberately does NOT release the slot —
    // ownership passes to the DngImage, which only reads it, and returns at
    // releaseToPool(), arbitrarily later. A held image must not stop the
    // idle release of everything else; the exit-time GPU release still
    // waits for it (gpu_exit_release_test TC-1436).
    final buffers = CeyxNativeBufferPool(maxBuffers: 2);
    CeyxDecodePool.nativeBufferPool = buffers;
    addTearDown(buffers.debugDisposeIdle);

    final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
    addTearDown(pool.dispose);

    expect(pool.isQuiescent, isTrue, reason: 'precondition: nothing held');

    final borrowed = buffers.acquireOrNull(64 * 1024)!;
    expect(buffers.hasOutstandingCheckouts, isTrue);
    expect(pool.isQuiescent, isTrue);

    buffers.release(borrowed);
    expect(pool.isQuiescent, isTrue);
  });

  test(
    'AC-S2/Q5: a buffer-pool WAITER defeats quiescence — capacity is already '
    'spoken for, so shrinking would free what someone is blocked on',
    () async {
      final buffers = CeyxNativeBufferPool(maxBuffers: 1);
      CeyxDecodePool.nativeBufferPool = buffers;
      addTearDown(buffers.debugDisposeIdle);

      final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
      addTearDown(pool.dispose);

      final held = buffers.acquireOrNull(64 * 1024)!;
      // At the cap with nothing idle: this one parks on the waiter queue.
      final blocked = buffers.acquire(64 * 1024);
      await _settle();
      expect(pool.isQuiescent, isFalse);

      buffers.release(held);
      final served = await blocked;
      expect(
        pool.isQuiescent,
        isTrue,
        reason: 'the waiter was served; a checkout alone is not activity',
      );
      buffers.release(served);
      expect(pool.isQuiescent, isTrue);
    },
  );

  test(
    'AC-S2/Q6: quiescenceChanges emits TRANSITIONS only — false on admission, '
    'true when the last job is gone; a checkout outside a decode is no edge',
    () async {
      final buffers = CeyxNativeBufferPool(maxBuffers: 2);
      CeyxDecodePool.nativeBufferPool = buffers;
      addTearDown(buffers.debugDisposeIdle);

      final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
      addTearDown(pool.dispose);

      final events = <bool>[];
      final sub = pool.quiescenceChanges.listen(events.add);
      addTearDown(sub.cancel);
      await _settle();

      expect(
        events,
        isEmpty,
        reason: 'no initial event: a subscriber reads isQuiescent itself',
      );

      await pool.submit(CeyxPoolJobType.probe, 'a.dng');
      await _settle();

      expect(
        events,
        <bool>[false, true],
        reason: 'exactly one leave and one return, no intermediate chatter',
      );

      // A buffer taken OUTSIDE any decode has no writer: no edge.
      final borrowed = buffers.acquireOrNull(64 * 1024)!;
      await _settle();
      expect(events, <bool>[false, true]);

      buffers.release(borrowed);
      await _settle();
      expect(events, <bool>[false, true]);
    },
  );

  test('AC-S2/Q7: the pooled decode route holds its slot across the whole job, '
      'and quiescence returns only after the payload is freed', () async {
    final buffers = CeyxNativeBufferPool(maxBuffers: 2);
    CeyxDecodePool.nativeBufferPool = buffers;
    CeyxDecodePool.debugLibraryLoads = true;
    addTearDown(buffers.debugDisposeIdle);

    final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
    addTearDown(pool.dispose);

    final job = pool.submit(CeyxPoolJobType.probe, 'a.dng');
    expect(pool.isQuiescent, isFalse);
    await job;
    await _settle();
    expect(pool.isQuiescent, isTrue);
  });

  test(
    'AC-S2/Q8 (POLICY WIRING): a shrink-capable buffer pool gets a default '
    'policy with no host wiring, and it is ARMED once work settles',
    () async {
      // idleFloor < maxBuffers == "this pool was built to shrink", which is
      // the activation condition. Production reaches it via
      // CeyxNativeBufferPool.shared (idleFloor: 0).
      final buffers = CeyxNativeBufferPool(maxBuffers: 2, idleFloor: 1);
      CeyxDecodePool.nativeBufferPool = buffers;
      addTearDown(buffers.debugDisposeIdle);

      final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
      // Disposing the pool is what cancels the policy's timer; without it the
      // test would end with a pending Timer.
      addTearDown(pool.dispose);

      expect(
        pool.debugShrinkPolicy,
        isNull,
        reason:
            'bound on first submit, not at construction: the host assigns '
            'nativeBufferPool after constructing the pool',
      );

      await pool.submit(CeyxPoolJobType.probe, 'a.dng');
      await _settle();

      expect(pool.debugShrinkPolicy, isNotNull);
      expect(
        pool.debugShrinkPolicy!.debugArmed,
        isTrue,
        reason:
            'the job finished, so the quiet window '
            'must be running — this is the end-to-end proof that the stream '
            'reaches the policy with no Halcyon-side wiring',
      );
      expect(identical(pool.debugShrinkPolicy!.pool, buffers), isTrue);
    },
  );

  group('native work outside the pool (display-surface decode, warm-up)', () {
    late _FakeTimerScheduler scheduler;
    late int funnelCalls;
    late CeyxNativeBufferPool buffers;

    setUp(() {
      scheduler = _FakeTimerScheduler();
      funnelCalls = 0;
      CeyxDecodePool.debugShrinkTimerFactory = scheduler.create;
      CeyxNativeBufferPool.debugArenaIdleShrinkOverride = (int floor) {
        funnelCalls++;
        return 0;
      };
      buffers = CeyxNativeBufferPool(maxBuffers: 2, idleFloor: 1);
      CeyxDecodePool.nativeBufferPool = buffers;
    });

    tearDown(() {
      CeyxDecodePool.debugShrinkTimerFactory = null;
      CeyxNativeBufferPool.debugArenaIdleShrinkOverride = null;
      buffers.debugDisposeIdle();
    });

    test('native work in flight blocks the idle release, and the release runs '
        'once 5 s after it ends', () async {
      final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
      addTearDown(pool.dispose);
      // A finished pool job leaves the policy armed: the state in which a
      // display-surface decode used to start under a running quiet window.
      await pool.submit(CeyxPoolJobType.probe, 'a.dng');
      await _settle();
      expect(scheduler.activeTimer, isNotNull, reason: 'precondition: armed');

      final work = Completer<void>();
      final tracked = pool.trackNativeWork(() => work.future);
      await _settle();

      scheduler.activeTimer?.fire();
      expect(
        funnelCalls,
        0,
        reason:
            'the native funnel deletes every lane parameter cache; running '
            'it under a live native decode is a use-after-free',
      );
      expect(pool.isQuiescent, isFalse);

      work.complete();
      await tracked;
      await _settle();

      expect(pool.isQuiescent, isTrue);
      final timer = scheduler.activeTimer;
      expect(timer, isNotNull, reason: 'the end of the work arms the window');
      expect(timer!.duration, kPoolShrinkQuietWindow);
      timer.fire();
      expect(funnelCalls, 1);
    });

    test(
      'native work alone, with no pool submit ever, arms the idle release',
      () async {
        final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
        addTearDown(pool.dispose);

        await pool.trackNativeWork(() async {});
        await _settle();

        expect(
          pool.debugShrinkPolicy?.debugArmed,
          isTrue,
          reason:
              'a host that only warms up or only decodes into a display '
              'surface never submits; its memory must still go back',
        );
        scheduler.activeTimer!.fire();
        expect(funnelCalls, 1);
      },
    );
  });
}

/// Drains pending microtasks AND the event-loop turn, so a
/// microtask-coalesced quiescence note has actually published before an
/// assertion reads it.
Future<void> _settle() async {
  await Future<void>.delayed(Duration.zero);
  await Future<void>.delayed(Duration.zero);
}

class _FakeTimer implements Timer {
  _FakeTimer(this.duration, this._callback);

  final Duration duration;
  final void Function() _callback;
  bool _active = true;

  @override
  bool get isActive => _active;

  @override
  int get tick => 0;

  @override
  void cancel() => _active = false;

  void fire() {
    if (!_active) return;
    _active = false;
    _callback();
  }
}

class _FakeTimerScheduler {
  final List<_FakeTimer> timers = <_FakeTimer>[];

  Timer create(Duration duration, void Function() callback) {
    final timer = _FakeTimer(duration, callback);
    timers.add(timer);
    return timer;
  }

  /// The one timer still pending, or null when the policy is not armed.
  _FakeTimer? get activeTimer {
    final active = timers.where((timer) => timer.isActive).toList();
    return active.isEmpty ? null : active.single;
  }
}
