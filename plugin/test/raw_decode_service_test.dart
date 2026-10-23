import 'dart:io';

import 'package:flutter_test/flutter_test.dart';

import 'package:ceyx/src/dng_decoder_service.dart';
import 'package:ceyx/src/native_buffer_pool.dart';
import 'package:ceyx/src/raw_error_codes.dart';
import 'support/native_fixtures.dart';

/// Service-layer contract for the generic RAW route (Phase 18 spec §3.2, §4).
///
/// TEST ORDER MATTERS. The zero-copy tests hand a native buffer to a
/// NativeFinalizer, which only runs on GC — so a zero-copy decode leaves the
/// RGBA pool checked out for the rest of the file. Every pool==0 assertion is
/// therefore declared BEFORE the first zero-copy decode. Do not reorder.
///
/// flutter test runs with cwd == package root (plugin/).
void main() {
  final dylibPath = File(builtDylibPath).absolute.path;
  final rafPath = File(rawFujiSamplePath).absolute.path;
  final arwPath = File(rawArwSamplePath).absolute.path;
  final dngPath = File(losslessDngSamplePath).absolute.path;

  setUpAll(() {
    for (final p in <String>[dylibPath, rafPath, arwPath, dngPath]) {
      expect(File(p).existsSync(), isTrue, reason: 'missing fixture: $p');
    }
  });

  test(
    'decode() renders raw_sample.arw and leaves the pool empty after release',
    () async {
      final service = DngDecoderService(libraryPath: dylibPath);
      final image = service.decode(arwPath);

      expect(image.width, greaterThan(0));
      expect(image.height, greaterThan(0));
      expect(image.rgbaData.length, image.width * image.height * 4);
      image.releaseToPool();
      // The explicit release returns the slot deterministically, so this
      // assertion does not depend on GC.
      // WP5: was service.poolCheckedOut (the native pool gauge, now deleted
      // with the pool). CeyxNativeBufferPool.debugTotalLiveAddresses is the
      // user-designated equivalent-strength replacement and has MORE reach:
      // it counts live checkouts across every pool on the isolate.
      expect(CeyxNativeBufferPool.debugTotalLiveAddresses, 0);
    },
    timeout: const Timeout(Duration(minutes: 3)),
  );

  test('a nonexistent RAW file throws RawDecodeException without leaking', () {
    final service = DngDecoderService(libraryPath: dylibPath);
    expect(
      () => service.decode('/definitely/missing/file.raf'),
      throwsA(
        isA<RawDecodeException>()
            .having(
              (e) => e.errorName,
              'errorName',
              anyOf(
                'kRawErrProbeFailed',
                'kRawErrParseFailed',
                'kRawErrNullPath',
              ),
            )
            .having((e) => e.isCancelled, 'isCancelled', isFalse),
      ),
    );
    // Failure path: nothing was handed out, so nothing is live.
    expect(CeyxNativeBufferPool.debugTotalLiveAddresses, 0);
  });

  test('an unsupported extension throws DngDecodeException with the '
      'supported list', () {
    final service = DngDecoderService(libraryPath: dylibPath);
    expect(
      () => service.decode('/some/photo.jpg'),
      throwsA(
        isA<DngDecodeException>()
            .having((e) => e.errorCode, 'errorCode', DngErrorCode.parseFailed)
            .having((e) => e.message, 'message', contains('raf'))
            .having((e) => e.message, 'message', contains('dng')),
      ),
    );
    expect(CeyxNativeBufferPool.debugTotalLiveAddresses, 0);
  });
}
