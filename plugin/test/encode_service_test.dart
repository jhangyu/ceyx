import 'dart:io';

import 'package:flutter_test/flutter_test.dart';

import 'package:ceyx/src/codec_format.dart';
import 'package:ceyx/src/encode_service.dart';
import 'support/native_fixtures.dart';

/// The RGBA8 -> JPEG/WebP encode surface (native/include/ceyx_encode_api.h)
/// rejects a zero pixel address at the boundary. Runs against the real
/// shipped dylib; flutter test's cwd is the package root (plugin/).
void main() {
  final dylibPath = File(builtDylibPath).absolute.path;

  setUpAll(() {
    expect(
      File(dylibPath).existsSync(),
      isTrue,
      reason: 'shipped dylib missing at $dylibPath',
    );
  });

  test('encodeNative throws ArgumentError for a zero address', () async {
    final service = CeyxEncodeService(libraryPath: dylibPath);
    await expectLater(
      service.encodeNative(
        rgbaAddress: 0,
        format: CeyxImageFormat.jpeg,
        width: 2,
        height: 2,
      ),
      throwsA(isA<ArgumentError>()),
    );
  });

  test(
    'encodeJpegFromNativeRgba throws ArgumentError for a zero address',
    () async {
      final service = CeyxEncodeService();
      await expectLater(
        service.encodeJpegFromNativeRgba(
          rgbaAddress: 0,
          width: 4,
          height: 4,
          quality: 70,
        ),
        throwsA(isA<ArgumentError>()),
      );
    },
  );
}
