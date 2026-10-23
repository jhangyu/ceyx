import 'package:ceyx/ceyx.dart';
import 'package:flutter_test/flutter_test.dart';

import 'decode_pool_test.dart' show fakePoolWorker;

/// mem8 T14 (SR-9b) — the output format threaded through the decode pool.
///
/// F3 IS THE LOAD-BEARING CASE. The pool deduplicates on TWO keys that fail in
/// opposite ways when a dimension is forgotten:
///
/// * the job key is a POSITIONAL RECORD — a missing element is a compile
///   error at every construction site, so it needs no test;
/// * the size-cache key is a STRING — an rgba8 probe and a yuv420 probe for
///   the same path+maxDim collide SILENTLY and the second is served the
///   first's byte count. A yuv420 decode handed a 4 B/px figure merely wastes
///   memory; an rgba8 decode handed a 1.5 B/px figure OVERFLOWS ITS SLOT.
///
/// That asymmetry is why the string key gets a dedicated red-first case and
/// the record key gets only the cheap F4 sanity check.
void main() {
  group('CeyxOutputFormat byte counts', () {});

  group('coalescing keys carry the format', () {
    test(
      'TC-1319 (F3): the size cache does not collide across formats',
      () async {
        final pool = CeyxDecodePool(width: 1, entryPoint: fakePoolWorker);
        addTearDown(pool.dispose);

        pool.debugSeedSizeCache(
          '/tmp/a.dng',
          2800,
          100,
          CeyxOutputFormat.yuv420,
        );

        expect(
          pool.debugSizeCacheLookup('/tmp/a.dng', 2800, CeyxOutputFormat.rgba8),
          isNull,
          reason:
              'an rgba8 lookup served the yuv420 entry would size a 4 B/px '
              'decode with a 1.5 B/px figure and overflow the slot',
        );
        expect(
          pool.debugSizeCacheLookup(
            '/tmp/a.dng',
            2800,
            CeyxOutputFormat.yuv420,
          ),
          100,
        );
      },
    );
  });
}
