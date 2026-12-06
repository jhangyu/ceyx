import 'dart:async';
import 'dart:ffi';
import 'dart:isolate';

import 'package:ceyx/ceyx.dart';
// WP10 wire tag. Imported from src with an explicit `show` rather than added
// to the package barrel: `plugin/lib/ceyx.dart` is outside this task's file
// ownership (plan A2.13), and the `show` keeps the import unambiguous against
// the barrel above. Precedent: encode_service_test.dart:8.
import 'package:ceyx/src/decode_pool.dart' show kMsgResize;
import 'package:ffi/ffi.dart' show calloc, malloc;
import 'package:flutter_test/flutter_test.dart';

/// WP6 Step 7.1-7.3: the fixed-slot native buffer pool.
///
/// These tests are written BEFORE the implementation exists (plan Step 7.1);
/// the recorded red is a compile error naming `CeyxNativeBufferPool`.
///
/// Every allocation here is a REAL native allocation (the pool mallocs), so
/// each test releases everything it acquires — an unreleased buffer is a leak
/// in the test process, not just a failed assertion.
void main() {
  test('TC-1060: a pooled buffer is reused, not reallocated', () async {
    final pool = CeyxNativeBufferPool(maxBuffers: 2);
    addTearDown(pool.debugDisposeIdle);
    for (var i = 0; i < 6; i++) {
      final b = await pool.acquire(1024);
      pool.release(b);
    }
    expect(pool.debugAllocations, lessThanOrEqualTo(2));
    expect(pool.debugExplicitReleases, 6);
    expect(pool.debugFinalizerReleases, 0);
    expect(pool.debugCheckedOut, 0);
  });

  test(
    'TC-1061: allocations stay bounded by maxBuffers over 3x maxBuffers cycles',
    () async {
      const maxBuffers = 3;
      final pool = CeyxNativeBufferPool(maxBuffers: maxBuffers);
      addTearDown(pool.debugDisposeIdle);
      for (var i = 0; i < 3 * maxBuffers; i++) {
        final b = await pool.acquire(4096);
        pool.release(b);
      }
      // Sequential acquire/release can never need more than ONE buffer; the
      // bound that matters is that it never grows past the cap.
      expect(pool.debugAllocations, lessThanOrEqualTo(maxBuffers));
      expect(pool.debugExplicitReleases, 3 * maxBuffers);
      expect(pool.debugFinalizerReleases, 0);
    },
  );

  // -------------------------------------------------------------------
  // AC7.3 — exhaustion WAITS, it never allocates past maxBuffers.
  // -------------------------------------------------------------------
  test('TC-1062: exhaustion waits instead of allocating', () async {
    final pool = CeyxNativeBufferPool(maxBuffers: 2);
    addTearDown(pool.debugDisposeIdle);
    final a = await pool.acquire(1024);
    final b = await pool.acquire(1024);
    var third = false;
    CeyxNativeBuffer? thirdBuffer;
    unawaited(
      pool.acquire(1024).then((buf) {
        third = true;
        thirdBuffer = buf;
      }),
    );
    await Future<void>.delayed(Duration.zero);
    expect(third, isFalse, reason: 'the third acquire must not complete');
    expect(pool.debugWaitsForCapacity, 1);
    expect(pool.debugAllocations, 2);

    pool.release(a);
    await Future<void>.delayed(Duration.zero);
    expect(third, isTrue, reason: 'a released buffer must satisfy the waiter');
    expect(pool.debugAllocations, 2, reason: 'no allocation past maxBuffers');

    pool.release(b);
    pool.release(thirdBuffer!);
  });

  test('TC-1063: a waiter is handed the returned buffer directly, and a buffer '
      'handed to a waiter is NOT counted as idle', () async {
    final pool = CeyxNativeBufferPool(maxBuffers: 1);
    addTearDown(pool.debugDisposeIdle);
    final a = await pool.acquire(64);
    final pending = pool.acquire(64);
    await Future<void>.delayed(Duration.zero);
    pool.release(a);
    final handed = await pending;
    expect(handed.address, a.address, reason: 'the same slot is reused');
    expect(handed.released, isFalse, reason: 're-checked-out, not idle');
    expect(pool.debugCheckedOut, 1);
    expect(pool.debugIdleCount, 0);
    pool.release(handed);
    expect(pool.debugCheckedOut, 0);
  });

  // -------------------------------------------------------------------
  // AC7.4 — a double release is a no-op, not a double free.
  // -------------------------------------------------------------------
  test('TC-1064: a double release is a no-op', () async {
    final pool = CeyxNativeBufferPool(maxBuffers: 1);
    addTearDown(pool.debugDisposeIdle);
    final b = await pool.acquire(1024);
    pool.release(b);
    pool.release(b);
    expect(pool.debugExplicitReleases, 1);
    expect(pool.debugCheckedOut, 0);
    expect(pool.debugIdleCount, 1, reason: 'returned exactly once');
  });

  test(
    'TC-1066: a request larger than an idle buffer allocates a new slot rather '
    'than handing back an undersized one',
    () async {
      final pool = CeyxNativeBufferPool(maxBuffers: 2);
      addTearDown(pool.debugDisposeIdle);
      // R4: every pooled allocation is rounded UP to a 16384-byte multiple
      // (the zero-copy alignment contract), so a request has to cross a
      // 16384 boundary to actually exceed an idle buffer's real capacity --
      // 64 and 4096 both round to the SAME 16384-byte slot and would
      // legitimately be reused. 20000 rounds to 32768, which genuinely
      // exceeds the first slot's rounded 16384 capacity.
      final small = await pool.acquire(64);
      pool.release(small);
      final big = await pool.acquire(20000);
      expect(big.capacity, greaterThanOrEqualTo(20000));
      expect(big.address, isNot(small.address));
      pool.release(big);
    },
  );

  // -------------------------------------------------------------------
  // The pooled route end to end, on the wiring that Step 7.4 would feed in
  // production: the buffer is acquired on the MAIN isolate, the worker writes
  // into that pre-acquired address, and end-of-consumption returns the slot for
  // immediate reuse instead of waiting for GC.
  // -------------------------------------------------------------------
  test(
    'TC-1069: a pool-owned decode payload is returned by releaseToPool and the '
    'slot is reusable immediately, with the safety net never firing',
    () async {
      final buffers = CeyxNativeBufferPool(maxBuffers: 1);
      addTearDown(buffers.debugDisposeIdle);
      CeyxDecodePool.nativeBufferPool = buffers;
      addTearDown(
        () => CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool.shared,
      );

      final slot = await buffers.acquire(2 * 2 * 4);
      final pool = CeyxDecodePool(width: 1, entryPoint: _addressWorker);
      addTearDown(pool.dispose);

      final outcome = await pool.submit(
        CeyxPoolJobType.decode,
        'addr:${slot.address}.dng',
        generation: pool.generation,
      );
      final image = outcome.value as DngImage;
      expect(image.nativeAddress, slot.address);
      expect(buffers.debugCheckedOut, 1, reason: 'still being consumed');
      expect(image.rgbaData.length, 2 * 2 * 4);

      image.releaseToPool();
      expect(buffers.debugExplicitReleases, 1);
      expect(buffers.debugCheckedOut, 0);
      expect(buffers.debugIdleCount, 1, reason: 'reusable immediately');
      expect(
        buffers.debugFinalizerReleases,
        0,
        reason: 'safety net must not fire',
      );

      // Idempotent, and no second reclaim of the same slot.
      image.releaseToPool();
      expect(buffers.debugExplicitReleases, 1);

      final again = await buffers.acquire(2 * 2 * 4);
      expect(again.address, slot.address, reason: 'the slot was reused');
      expect(buffers.debugAllocations, 1, reason: 'no reallocation');
      buffers.release(again);
    },
  );

  // -------------------------------------------------------------------
  // WP10 (plan AMENDMENT 2 Task 12 + AMENDMENT 2b addendum): the pooled
  // decode-into route. The slot is acquired on the MAIN isolate and its
  // ADDRESS travels in the job message; the worker writes into it and never
  // touches CeyxNativeBufferPool.
  //
  // Every one of these asserts `debugFinalizerReleases == 0` (AC12.6): the
  // safety net firing means something escaped the explicit release path.
  // -------------------------------------------------------------------

  // AC12.1 — TC-1070
  test(
    'TC-1070: the pre-acquired address travels in the job message and the slot '
    'stays checked out until consumption ends',
    () async {
      final buffers = CeyxNativeBufferPool(maxBuffers: 2);
      addTearDown(buffers.debugDisposeIdle);
      CeyxDecodePool.nativeBufferPool = buffers;
      addTearDown(
        () => CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool.shared,
      );
      CeyxDecodePool.debugLibraryLoads = true;
      addTearDown(() => CeyxDecodePool.debugLibraryLoads = null);

      final pool = CeyxDecodePool(width: 1, entryPoint: _dstAddressWorker);
      addTearDown(pool.dispose);
      pool.debugSeedSizeCache('a.dng', null, 2 * 2 * 4);

      final outcome = await pool.submit(
        CeyxPoolJobType.decode,
        'a.dng',
        generation: pool.generation,
      );
      final image = outcome.value! as DngImage;

      expect(
        image.nativeAddress,
        isNot(0),
        reason: 'the worker must have been given an address',
      );
      expect(buffers.debugCheckedOut, 1, reason: 'still being consumed');

      final second = await buffers.acquire(2 * 2 * 4);
      expect(
        second.address,
        isNot(image.nativeAddress),
        reason: 'a live slot must not be handed out twice',
      );
      buffers.release(second);

      image.releaseToPool();
      expect(buffers.debugExplicitReleases, 2);
      expect(
        buffers.debugFinalizerReleases,
        0,
        reason: 'safety net must not fire',
      );
    },
  );

  // AC12.2 — TC-1071
  test(
    'TC-1071: a resize response releases the undersized slot, re-acquires the '
    'exact size, and re-dispatches exactly once',
    () async {
      final buffers = CeyxNativeBufferPool(maxBuffers: 2);
      addTearDown(buffers.debugDisposeIdle);
      CeyxDecodePool.nativeBufferPool = buffers;
      addTearDown(
        () => CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool.shared,
      );
      CeyxDecodePool.debugLibraryLoads = true;
      addTearDown(() => CeyxDecodePool.debugLibraryLoads = null);

      final pool = CeyxDecodePool(width: 1, entryPoint: _resizeOnceWorker);
      addTearDown(pool.dispose);
      pool.debugSeedSizeCache('b.dng', null, 2 * 2 * 4); // deliberately stale

      final outcome = await pool.submit(
        CeyxPoolJobType.decode,
        'b.dng',
        generation: pool.generation,
      );
      final image = outcome.value! as DngImage;

      expect(
        image.rgbaData.length,
        4 * 4 * 4,
        reason: 'the retry used the real size',
      );
      expect(
        pool.debugDispatchCountFor('b.dng'),
        2,
        reason: 'exactly one retry',
      );
      expect(buffers.debugCheckedOut, 1, reason: 'only the retry slot is live');
      expect(
        pool.debugSizeCacheFor('b.dng', null),
        4 * 4 * 4,
        reason: 'the cache learned the real size',
      );

      image.releaseToPool();
      expect(buffers.debugFinalizerReleases, 0);
    },
  );

  // R10.5 retained — TC-1078.
  //
  // TC-1072 no longer proves termination, because its worker stops refusing
  // once the buffer is withdrawn. This one keeps that guarantee against a
  // PATHOLOGICAL worker that refuses unconditionally — including on the
  // unpooled fallback, where it was given no buffer to refuse. That is a
  // broken worker rather than a real file, and it must still terminate: an
  // unbounded resize loop hangs a decode forever.
  test(
    'TC-1078: a worker that refuses even the unpooled fallback fails the job '
    'rather than looping forever',
    () async {
      final buffers = CeyxNativeBufferPool(maxBuffers: 2);
      addTearDown(buffers.debugDisposeIdle);
      CeyxDecodePool.nativeBufferPool = buffers;
      addTearDown(
        () => CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool.shared,
      );
      CeyxDecodePool.debugLibraryLoads = true;
      addTearDown(() => CeyxDecodePool.debugLibraryLoads = null);

      final pool = CeyxDecodePool(width: 1, entryPoint: _alwaysResizeWorker);
      addTearDown(pool.dispose);
      pool.debugSeedSizeCache('p.dng', null, 2 * 2 * 4);

      await expectLater(
        pool.submit(
          CeyxPoolJobType.decode,
          'p.dng',
          generation: pool.generation,
        ),
        throwsA(isA<StateError>()),
      );
      expect(
        pool.debugDispatchCountFor('p.dng'),
        3,
        reason: 'initial + pooled retry + unpooled fallback, then it stops',
      );
      expect(
        buffers.debugCheckedOut,
        0,
        reason: 'every slot was returned on the failure path',
      );
      expect(buffers.debugFinalizerReleases, 0);
    },
  );

  // -------------------------------------------------------------------
  // AC-S1 (pool idle-shrink campaign) — shrink to floor after a quiet
  // window, with hysteresis, never touching a checked-out buffer.
  //
  // Time is INJECTED (`CeyxNativeBufferPool.debugClock` + a manual timer
  // factory): a test that slept through the real 5s window would assert the
  // wall clock, not the policy.
  // -------------------------------------------------------------------
  group('AC-S1 idle shrink', () {
    late DateTime fakeNow;

    setUp(() {
      fakeNow = DateTime.utc(2026, 9, 12, 12);
      CeyxNativeBufferPool.debugClock = () => fakeNow;
    });

    tearDown(() {
      CeyxNativeBufferPool.debugClock = DateTime.now;
    });

    /// Brings [pool] to `count` idle pooled buffers by checking them all out
    /// at once (so the pool must really allocate `count` slots) and returning
    /// them.
    Future<void> fillIdle(CeyxNativeBufferPool pool, int count) async {
      final held = <CeyxNativeBuffer>[];
      for (var i = 0; i < count; i++) {
        held.add(await pool.acquire(4096));
      }
      for (final b in held) {
        pool.release(b);
      }
    }

    test('TC-1250: shrink frees idle buffers down to the floor', () async {
      final pool = CeyxNativeBufferPool(maxBuffers: 6, idleFloor: 2);
      addTearDown(pool.debugDisposeIdle);
      await fillIdle(pool, 6);
      expect(pool.debugIdleCount, 6);

      final freed = pool.shrinkToFloor();

      expect(freed, 4);
      expect(pool.debugIdleCount, 2);
      expect(pool.debugLiveBuffers, 2);
      expect(pool.debugShrinkEvents, 1);
      expect(pool.debugBuffersFreedByShrink, 4);

      // Already at the floor: a second call frees nothing and is not an event.
      expect(pool.shrinkToFloor(), 0);
      expect(pool.debugShrinkEvents, 1);
    });

    test(
      'TC-1251: a shrink never frees a checked-out buffer, frees idle ones',
      () async {
        final pool = CeyxNativeBufferPool(maxBuffers: 4, idleFloor: 2);
        addTearDown(pool.debugDisposeIdle);
        await fillIdle(pool, 4);
        final held = await pool.acquire(4096);
        addTearDown(() => pool.release(held));

        final freed = pool.shrinkToFloor();

        // 3 idle + 1 held = 4 live; the floor counts live buffers, so 2 idle go
        // and the held one stays.
        expect(freed, 2);
        expect(pool.debugShrinkRefusals, 0);
        expect(pool.debugShrinkEvents, 1);
        expect(pool.debugLiveBuffers, 2);
        expect(pool.debugLiveAddresses, contains(held.address));
        expect(held.released, isFalse);
      },
    );

    test(
      'TC-1260: an adopted buffer counts as outstanding but does not block a '
      'shrink',
      () async {
        final pool = CeyxNativeBufferPool(maxBuffers: 4, idleFloor: 2);
        addTearDown(pool.debugDisposeIdle);
        await fillIdle(pool, 4);
        // The worker-allocated escape hatch: not pooled, occupies no slot, but
        // it IS live RGBA a DngImage is still reading. It counts as
        // outstanding (the exit-time GPU release waits for it), but it is not
        // on the idle list, so the shrink frees the idle buffers around it.
        final adopted = pool.adoptUnpooled(malloc<Uint8>(4096).address, 4096);
        expect(pool.hasOutstandingCheckouts, isTrue);

        expect(pool.shrinkToFloor(), 2);
        expect(pool.debugShrinkRefusals, 0);
        expect(pool.debugIdleCount, 2);
        expect(pool.debugLiveAddresses, contains(adopted.address));

        pool.release(adopted); // frees it: unpooled buffers are not idled
        expect(pool.hasOutstandingCheckouts, isFalse);
        expect(pool.shrinkToFloor(), 0);
      },
    );

    test(
      'a shrink frees every idle buffer while another one is checked out',
      () async {
        var funnelCalls = 0;
        CeyxNativeBufferPool.debugArenaIdleShrinkOverride = (int floor) {
          funnelCalls++;
          return 0;
        };
        addTearDown(
          () => CeyxNativeBufferPool.debugArenaIdleShrinkOverride = null,
        );
        final pool = CeyxNativeBufferPool(maxBuffers: 4, idleFloor: 0);
        addTearDown(pool.debugDisposeIdle);
        await fillIdle(pool, 4);
        final held = await pool.acquire(4096);
        addTearDown(() => pool.release(held));
        expect(pool.debugIdleCount, 3, reason: 'precondition: 3 idle, 1 held');

        // Idle-list buffers have no writer: only a checked-out buffer can
        // still be written, so one held image must not pin the other three.
        expect(pool.shrinkToFloor(), 3);
        expect(pool.debugShrinkRefusals, 0);
        expect(pool.debugIdleCount, 0);
        expect(pool.debugLiveAddresses, <int>{held.address});
        expect(held.released, isFalse);
        expect(funnelCalls, 1);
      },
    );

    test('TC-1252: a shrink refuses while a waiter is queued', () async {
      final pool = CeyxNativeBufferPool(maxBuffers: 2, idleFloor: 1);
      addTearDown(pool.debugDisposeIdle);
      final a = await pool.acquire(4096);
      final b = await pool.acquire(4096);
      final pending = pool.acquire(4096); // no slot: queues a waiter
      expect(pool.debugWaiterCount, 1);

      expect(pool.shrinkToFloor(), 0);
      expect(pool.debugShrinkRefusals, 1);

      pool.release(a);
      final served = await pending;
      pool.release(served);
      pool.release(b);
    });

    test(
      'TC-1258: after a shrink, no re-shrink within the grow lockout',
      () async {
        final scheduler = _FakeTimerScheduler();
        final pool = CeyxNativeBufferPool(maxBuffers: 4, idleFloor: 1);
        addTearDown(pool.debugDisposeIdle);
        await fillIdle(pool, 4);
        // quietWindow deliberately SHORTER than the lockout, so the lockout is
        // the binding rule and is observed on its own.
        final policy = CeyxPoolShrinkPolicy(
          pool,
          quietWindow: const Duration(milliseconds: 100),
          growLockout: const Duration(seconds: 1),
          timerFactory: scheduler.create,
        );
        addTearDown(policy.dispose);

        policy.onQuiescenceChanged(true);
        fakeNow = fakeNow.add(const Duration(seconds: 30));
        scheduler.fireLast();
        expect(pool.debugShrinkEvents, 1);
        expect(pool.debugIdleCount, 1);

        // Demand regrows the pool, then the app goes quiet again immediately.
        // TWO concurrent checkouts, because the pool is back at its floor of 1:
        // the first acquire reuses the surviving buffer (not a grow), the second
        // is the real allocation.
        final first = await pool.acquire(4096);
        final second = await pool.acquire(4096);
        pool.release(first);
        pool.release(second);
        policy.onQuiescenceChanged(false);
        policy.onQuiescenceChanged(true);
        fakeNow = fakeNow.add(const Duration(milliseconds: 100));
        scheduler.fireLast();

        // Quiet window satisfied, but only 100ms since the grow: refused and
        // rearmed for the remaining lockout.
        expect(pool.debugShrinkEvents, 1);
        expect(scheduler.last.duration, const Duration(milliseconds: 900));

        fakeNow = fakeNow.add(const Duration(milliseconds: 900));
        scheduler.fireLast();
        expect(pool.debugShrinkEvents, 2);
      },
    );

    test(
      'TC-1259: a false quiescence re-check at fire time vetoes the shrink',
      () async {
        final scheduler = _FakeTimerScheduler();
        final pool = CeyxNativeBufferPool(maxBuffers: 4, idleFloor: 2);
        addTearDown(pool.debugDisposeIdle);
        await fillIdle(pool, 4);
        var quiescentNow = false;
        final policy = CeyxPoolShrinkPolicy(
          pool,
          quietWindow: const Duration(seconds: 5),
          timerFactory: scheduler.create,
          isQuiescentNow: () => quiescentNow,
        );
        addTearDown(policy.dispose);

        policy.onQuiescenceChanged(true);
        fakeNow = fakeNow.add(const Duration(seconds: 5));
        scheduler.fireLast();
        // The pushed signal said quiet, the authoritative source says otherwise:
        // the decode pool wins.
        expect(pool.debugShrinkEvents, 0);
        expect(pool.debugIdleCount, 4);

        quiescentNow = true;
        policy.onQuiescenceChanged(false);
        policy.onQuiescenceChanged(true);
        fakeNow = fakeNow.add(const Duration(seconds: 5));
        scheduler.fireLast();
        expect(pool.debugShrinkEvents, 1);
      },
    );
  });
}

/// A [Timer] the test fires by hand, so the 5s/1s windows are asserted as
/// policy rather than as elapsed wall-clock time.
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

  /// Normal expiry: a cancelled timer does nothing.
  void fire() {
    if (!_active) return;
    _active = false;
    _callback();
  }

  /// Delivers the callback EVEN IF cancelled — models the real
  /// already-queued-callback race, which the policy must survive.
  void forceFire() {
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

  _FakeTimer get last => timers.last;

  void fireLast() => last.fire();
}

/// Stands in for the Step 7.4 worker: the RGBA output address is PRE-ACQUIRED
/// on the main isolate and travels in the job (here through the path string,
/// which is the only field this test double needs); the worker allocates
/// nothing and frees nothing.
void _addressWorker(List<Object?> bootstrap) {
  final poolPort = bootstrap[0] as SendPort;
  final jobs = ReceivePort('address-worker');
  jobs.listen((Object? message) {
    if (message is! List || message.isEmpty) return;
    if (message[0] == kMsgShutdown) {
      jobs.close();
      return;
    }
    if (message[0] != kMsgJob) return;
    final requestId = message[1] as int;
    final path = message[3] as String;
    final address = int.parse(path.split(':')[1].split('.')[0]);
    poolPort.send(<Object?>[kMsgResult, requestId, address, 2, 2, 1.0, 2.0]);
  });
  poolPort.send(<Object?>[kMsgReady, jobs.sendPort]);
}

// --- WP10 test doubles ---------------------------------------------------
// These differ from [_addressWorker] in one deliberate way: they read the
// address out of the JOB MESSAGE rather than out of the path string, because
// "the address travels in the job message" is precisely the wiring under test.
//
// Job wire shape (additive):
//   [kMsgJob, id, typeIndex, path, maxDim, encodeArgs?, dstAddress, dstCapacity]
// The two WP10 fields are present only when the main isolate pre-acquired a
// slot, so `message.length > 6` IS the degradation check.

/// Echoes the pre-acquired address back as the result address.
///
/// When no address was sent it does what the REAL worker does on the degraded
/// route (`decodeForPointerTransfer`): allocates its own buffer. Answering 0
/// instead would make the pool materialise a view over a null pointer, so
/// "no address" has to be observed some other way — hence the second signal
/// below.
///
/// SECOND SIGNAL: the received message LENGTH is reported back in the
/// `decodeMs` field. No other assertion in this file reads `decodeMs`, and it
/// lets a test assert the wire shape MECHANICALLY (`length == 5` means the two
/// WP10 fields are genuinely absent) instead of inferring absence from a
/// sentinel address. Absence is what TC-1073/TC-1076 are actually about.
void _dstAddressWorker(List<Object?> bootstrap) {
  final poolPort = bootstrap[0] as SendPort;
  final jobs = ReceivePort('dst-address-worker');
  jobs.listen((Object? message) {
    if (message is! List || message.isEmpty) return;
    if (message[0] == kMsgShutdown) {
      jobs.close();
      return;
    }
    if (message[0] != kMsgJob) return;
    final requestId = message[1] as int;
    final observedLength = message.length.toDouble();
    final dstAddress = message.length > 6
        ? message[6] as int
        : calloc<Uint8>(2 * 2 * 4).address;
    poolPort.send(<Object?>[
      kMsgResult,
      requestId,
      dstAddress,
      2,
      2,
      observedLength,
      2.0,
    ]);
  });
  poolPort.send(<Object?>[kMsgReady, jobs.sendPort]);
}

/// Refuses the FIRST decode with `kMsgResize(4x4)` — the stale-prediction case
/// the native `kDngErrDstTooSmall` / `kRawErrDstTooSmall` refusal produces —
/// and accepts the retry.
void _resizeOnceWorker(List<Object?> bootstrap) {
  final poolPort = bootstrap[0] as SendPort;
  var refused = false;
  final jobs = ReceivePort('resize-once-worker');
  jobs.listen((Object? message) {
    if (message is! List || message.isEmpty) return;
    if (message[0] == kMsgShutdown) {
      jobs.close();
      return;
    }
    if (message[0] != kMsgJob) return;
    final requestId = message[1] as int;
    if (!refused) {
      refused = true;
      poolPort.send(<Object?>[kMsgResize, requestId, 4, 4]);
      return;
    }
    final dstAddress = message.length > 6 ? message[6] as int : 0;
    poolPort.send(<Object?>[kMsgResult, requestId, dstAddress, 4, 4, 1.0, 2.0]);
  });
  poolPort.send(<Object?>[kMsgReady, jobs.sendPort]);
}

/// A PATHOLOGICAL worker: refuses unconditionally, including on the unpooled
/// fallback where it was handed no buffer at all. Not a real file — a broken
/// worker. Proves the resize path terminates rather than looping forever
/// (R10.5), which TC-1072 no longer proves now that it falls back.
void _alwaysResizeWorker(List<Object?> bootstrap) {
  final poolPort = bootstrap[0] as SendPort;
  final jobs = ReceivePort('always-resize-worker');
  jobs.listen((Object? message) {
    if (message is! List || message.isEmpty) return;
    if (message[0] == kMsgShutdown) {
      jobs.close();
      return;
    }
    if (message[0] != kMsgJob) return;
    poolPort.send(<Object?>[kMsgResize, message[1] as int, 4, 4]);
  });
  poolPort.send(<Object?>[kMsgReady, jobs.sendPort]);
}
