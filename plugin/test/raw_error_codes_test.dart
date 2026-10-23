// Error-scale classification of RawErrorCode. The Dart/C value mirror is
// checked in error_code_mirrors_test.dart. Pure Dart: no dylib.
import 'package:flutter_test/flutter_test.dart';

import 'package:ceyx/src/raw_error_codes.dart';

void main() {
  test('isRawError separates RAW codes from DNG codes', () {
    for (final dngCode in <int>[
      0,
      -1,
      -2,
      -3,
      -4,
      -5,
      -6,
      -7,
      -8,
      -100,
      -101,
    ]) {
      expect(
        RawErrorCode.isRawError(dngCode),
        isFalse,
        reason: 'DNG code $dngCode must not be classified RAW',
      );
    }
    for (var code = -201; code >= -211; code--) {
      expect(RawErrorCode.isRawError(code), isTrue);
    }
    // Codes below the current floor stay RAW-classified by design.
    expect(RawErrorCode.isRawError(-300), isTrue);
    // ...but only down to the bottom of the RAW block. -301 and below is the
    // HEIF block; an open-ended `code <= -201` claimed those
    // too, which made the "disjoint blocks" contract untrue in practice.
    for (final heifCode in <int>[-301, -305, -310, -999]) {
      expect(
        RawErrorCode.isRawError(heifCode),
        isFalse,
        reason: 'HEIF code $heifCode must not be claimed by the RAW scale',
      );
    }
  });
}
