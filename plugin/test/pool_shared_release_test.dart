// Regression: two decode() callers coalesced onto one in-flight job used to
// receive ONE DngImage with ONE release flag, so the first caller's
// releaseToPool() returned the slot while the second caller still read it;
// the next decode then overwrote the second caller's pixels. Each coalesced
// caller now holds its own release, and only the last one returns the slot.
import 'dart:ffi';
import 'dart:isolate';

import 'package:ceyx/ceyx.dart';
import 'package:flutter_test/flutter_test.dart';

/// Fake pooled worker: fills the pool-owned destination slot (job index 6)
/// with a path-specific byte so a reuse of the slot is observable.
void _patternPoolWorker(List<Object?> bootstrap) {
  final poolPort = bootstrap[0] as SendPort;
  final jobs = ReceivePort();
  jobs.listen((Object? message) {
    final msg = message as List<Object?>;
    if (msg[0] == kMsgShutdown) {
      jobs.close();
      return;
    }
    if (msg[0] == kMsgConfigSlots) {
      poolPort.send(<Object?>[kMsgSlotsAck, msg[1] as int, 0, 0, 0, 0]);
      return;
    }
    final requestId = msg[1] as int;
    final type = CeyxPoolJobType.values[msg[2] as int];
    if (type == CeyxPoolJobType.probeSize) {
      poolPort.send(<Object?>[kMsgResult, requestId, 4, 4]);
      return;
    }
    final path = msg[3] as String;
    final dst = msg[6] as int;
    final pattern = path.startsWith('A') ? 0xAA : 0xBB;
    Pointer<Uint8>.fromAddress(dst).asTypedList(64).fillRange(0, 64, pattern);
    poolPort.send(<Object?>[kMsgResult, requestId, dst, 4, 4, 0.0, 0.0]);
  });
  poolPort.send(<Object?>[kMsgReady, jobs.sendPort]);
}

void main() {
  late CeyxNativeBufferPool buffers;
  late CeyxDecodePool pool;

  setUp(() {
    buffers = CeyxNativeBufferPool(maxBuffers: 1);
    CeyxDecodePool.nativeBufferPool = buffers;
    CeyxDecodePool.debugLibraryLoads = true;
    pool = CeyxDecodePool(width: 1, entryPoint: _patternPoolWorker);
  });

  tearDown(() {
    pool.dispose();
    for (final address in buffers.debugLiveAddresses) {
      buffers.tryReleaseByAddress(address);
    }
    buffers.debugDisposeIdle();
    CeyxDecodePool.nativeBufferPool = CeyxNativeBufferPool.shared;
    CeyxDecodePool.debugLibraryLoads = null;
  });

  test(
    'coalesced decode: the slot returns only at the LAST caller release',
    () async {
      final first = pool.decode('A.dng');
      final second = pool.decode('A.dng');
      final a = await first;
      final b = await second;
      expect(pool.debugCoalescedCount, 1);
      expect(a.nativeAddress, b.nativeAddress);
      expect(buffers.debugCheckedOut, 1);

      a.releaseToPool();
      a.releaseToPool(); // repeated release by one holder counts once
      expect(
        buffers.debugCheckedOut,
        1,
        reason: 'the second caller still holds the slot',
      );
      expect(b.rgbaData[0], 0xAA);

      b.releaseToPool();
      expect(buffers.debugCheckedOut, 0);

      // The slot is free again: the next decode reuses it.
      final c = await pool.decode('B.dng');
      expect(c.nativeAddress, a.nativeAddress);
      expect(c.rgbaData[0], 0xBB);
      c.releaseToPool();
      expect(buffers.debugCheckedOut, 0);
    },
  );
}
