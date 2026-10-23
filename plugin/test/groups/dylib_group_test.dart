// Aggregated entry for the dylib group: the tests that load the freshly built
// native library and the in-repo samples. One entry file means Flutter
// compiles and boots once for the whole group. Run through
// native/tests/flutter_groups.py --group dart-dylib, which sets
// DNG_NATIVE_BUILD_DIR. A missing library or sample FAILS the group.
import 'package:ceyx/src/dng_decoder_service.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/native_fixtures.dart';
import '../decode_failure_error_code_test.dart' as decode_failure_error_code;
import '../dng_sized_decode_active_test.dart' as dng_sized_decode_active;
import '../encode_service_test.dart' as encode_service;
import '../native_buffer_pool_alignment_test.dart'
    as native_buffer_pool_alignment;
import '../pool_route_activation_test.dart' as pool_route_activation;
import '../raw_decode_service_test.dart' as raw_decode_service;
import '../service_pooled_arms_test.dart' as service_pooled_arms;
import '../service_resize_retry_test.dart' as service_resize_retry;

void main() {
  setUpAll(() {
    requireNativeFixtures();
    // One warm decode so the per-test timings exclude native/GPU cold start.
    final service = DngDecoderService(libraryPath: builtDylibPath)
      ..initialize();
    service.decode(losslessDngSamplePath).releaseToPool();
  });

  group('decode_failure_error_code', decode_failure_error_code.main);
  group('dng_sized_decode_active', dng_sized_decode_active.main);
  group('encode_service', encode_service.main);
  group('native_buffer_pool_alignment', native_buffer_pool_alignment.main);
  group('pool_route_activation', pool_route_activation.main);
  group('raw_decode_service', raw_decode_service.main);
  group('service_pooled_arms', service_pooled_arms.main);
  group('service_resize_retry', service_resize_retry.main);
}
