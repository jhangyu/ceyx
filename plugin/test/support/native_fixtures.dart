// Shared native-fixture paths for the dylib-group plugin tests. `flutter test`
// runs with cwd == package root (plugin/), so every path is relative to it.
// This file has no `_test.dart` suffix, so the runner never collects it as a
// suite.
import 'dart:io';

import 'package:flutter_test/flutter_test.dart';

/// In-repo lossless DNG sample used by several suites.
const String losslessDngSamplePath = '../image_samples/lossless_dng_sample.dng';

/// In-repo ARW sample used by several suites.
const String rawArwSamplePath = '../image_samples/raw_sample.arw';

/// In-repo RAF sample used by the RAW service suite.
const String rawFujiSamplePath = '../image_samples/raw_corpus/fuji_xt3.raf';

/// The freshly built native library: `DNG_NATIVE_BUILD_DIR` (the one override
/// every loader candidate list also honours), otherwise the default
/// native/build output. The file name is the per-host one the loader uses.
String get builtDylibPath {
  final directory =
      Platform.environment['DNG_NATIVE_BUILD_DIR'] ?? '../native/build';
  final fileName = Platform.isMacOS
      ? 'libdng_decoder_native.dylib'
      : Platform.isWindows
      ? 'dng_decoder_native.dll'
      : 'libdng_decoder_native.so';
  return '$directory/$fileName';
}

/// Fails (never skips) when the built library or a sample is missing, so a
/// host without the fixtures cannot report a green run.
void requireNativeFixtures() {
  for (final path in <String>[
    builtDylibPath,
    losslessDngSamplePath,
    rawArwSamplePath,
    rawFujiSamplePath,
  ]) {
    expect(
      File(path).existsSync(),
      isTrue,
      reason: 'missing native fixture: ${File(path).absolute.path}',
    );
  }
}
