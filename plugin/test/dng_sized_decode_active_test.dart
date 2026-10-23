import 'dart:io';

import 'package:flutter_test/flutter_test.dart';

import 'package:ceyx/src/decode_pool.dart';
import 'support/native_fixtures.dart';

/// Covers the sized-decode path end-to-end.
///
/// The maxDim 0 / maxDim -1 test guards the "0 and negatives are treated as
/// no-request, never forwarded to native" contract clause
/// (round-1-dart-handoff.md §3.3).
///
/// flutter test runs with cwd == package root (plugin/), so all
/// paths below are resolved relative to Directory.current.
void main() {
  final dylibPath = File(shippedDylibPath).absolute.path;
  final samplePath = File(losslessDngSamplePath).absolute.path;

  setUpAll(() {
    expect(
      File(dylibPath).existsSync(),
      isTrue,
      reason: 'shipped dylib missing at $dylibPath',
    );
    expect(
      File(samplePath).existsSync(),
      isTrue,
      reason: 'sample DNG missing at $samplePath',
    );
  });

  test(
    'pool decode(maxDim: 0) and (maxDim: -1) still use the old entry '
    'regardless of sized-symbol availability (0/negative = "no request", '
    'never forwarded to native)',
    () async {
      final pool = CeyxDecodePool(width: 1, libraryPath: dylibPath);
      addTearDown(pool.dispose);
      final baseline = await pool.decode(samplePath);
      final zero = await pool.decode(samplePath, maxDim: 0);
      final negative = await pool.decode(samplePath, maxDim: -1);
      addTearDown(baseline.releaseToPool);
      addTearDown(zero.releaseToPool);
      addTearDown(negative.releaseToPool);

      expect(zero.width, equals(baseline.width));
      expect(zero.height, equals(baseline.height));
      expect(negative.width, equals(baseline.width));
      expect(negative.height, equals(baseline.height));
    },
    timeout: const Timeout(Duration(minutes: 2)),
  );
}
