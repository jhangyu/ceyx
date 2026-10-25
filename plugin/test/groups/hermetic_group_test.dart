// Aggregated entry for the hermetic group: every plugin test that needs no
// native library. One entry file means Flutter compiles and boots once for
// the whole group. Run with DNG_NATIVE_BUILD_DIR unset, through
// native/tests/flutter_groups.py --group dart-hermetic.
//
// gpu_exit_release_test enters a terminal shutdown state, so it stays LAST.
import 'package:flutter_test/flutter_test.dart';

import '../error_code_mirrors_test.dart' as error_code_mirrors;
import '../encode_error_codes_test.dart' as encode_error_codes;
import '../still_error_codes_test.dart' as still_error_codes;
import '../raw_error_codes_test.dart' as raw_error_codes;
import '../dng_result_layout_test.dart' as dng_result_layout;
import '../encode_options_layout_test.dart' as encode_options_layout;
import '../output_format_contract_shape_test.dart'
    as output_format_contract_shape;
import '../output_format_threading_test.dart' as output_format_threading;
import '../raw_route_test.dart' as raw_route;
import '../native_rotation_bindings_test.dart' as native_rotation_bindings;
import '../arena_idle_shrink_test.dart' as arena_idle_shrink;
import '../decode_pool_test.dart' as decode_pool;
import '../encode_yuv420_bindings_test.dart' as encode_yuv420_bindings;
import '../native_buffer_pool_test.dart' as native_buffer_pool;
import '../pool_adoption_test.dart' as pool_adoption;
import '../pool_error_delivery_test.dart' as pool_error_delivery;
import '../pool_live_address_gauge_test.dart' as pool_live_address_gauge;
import '../pool_probe_ceiling_test.dart' as pool_probe_ceiling;
import '../pool_quiescence_test.dart' as pool_quiescence;
import '../pool_result_length_format_test.dart' as pool_result_length_format;
import '../pool_safety_net_detach_test.dart' as pool_safety_net_detach;
import '../pool_selfalloc_fallback_test.dart' as pool_selfalloc_fallback;
import '../pool_shared_release_test.dart' as pool_shared_release;
import '../reclaim_cadence_test.dart' as reclaim_cadence;
import '../reclaim_request_test.dart' as reclaim_request;
import '../sequential_decode_wedge_regression_test.dart'
    as sequential_decode_wedge_regression;
import '../gpu_exit_release_test.dart' as gpu_exit_release;

void main() {
  group('error_code_mirrors', error_code_mirrors.main);
  group('encode_error_codes', encode_error_codes.main);
  group('still_error_codes', still_error_codes.main);
  group('raw_error_codes', raw_error_codes.main);
  group('dng_result_layout', dng_result_layout.main);
  group('encode_options_layout', encode_options_layout.main);
  group('output_format_contract_shape', output_format_contract_shape.main);
  group('output_format_threading', output_format_threading.main);
  group('raw_route', raw_route.main);
  group('native_rotation_bindings', native_rotation_bindings.main);
  group('arena_idle_shrink', arena_idle_shrink.main);
  group('decode_pool', decode_pool.main);
  group('encode_yuv420_bindings', encode_yuv420_bindings.main);
  group('native_buffer_pool', native_buffer_pool.main);
  group('pool_adoption', pool_adoption.main);
  group('pool_error_delivery', pool_error_delivery.main);
  group('pool_live_address_gauge', pool_live_address_gauge.main);
  group('pool_probe_ceiling', pool_probe_ceiling.main);
  group('pool_quiescence', pool_quiescence.main);
  group('pool_result_length_format', pool_result_length_format.main);
  group('pool_safety_net_detach', pool_safety_net_detach.main);
  group('pool_selfalloc_fallback', pool_selfalloc_fallback.main);
  group('pool_shared_release', pool_shared_release.main);
  group('reclaim_cadence', reclaim_cadence.main);
  group('reclaim_request', reclaim_request.main);
  group(
    'sequential_decode_wedge_regression',
    sequential_decode_wedge_regression.main,
  );
  group('gpu_exit_release', gpu_exit_release.main);
}
