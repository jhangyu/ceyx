// Pure-Dart routing contract. Loads no dylib, so it runs anywhere.
import 'package:flutter_test/flutter_test.dart';

import 'package:ceyx/src/raw_route.dart';

void main() {
  group('decodeExtensionOf', () {
    test('returns empty string when the basename has no usable dot', () {
      expect(decodeExtensionOf('noext'), '');
      expect(decodeExtensionOf('trailing.'), '');
      expect(decodeExtensionOf('/a/b.dng/file'), '');
      expect(decodeExtensionOf(''), '');
    });
  });

  group('decodeRouteForPath', () {
    test('every RAW allowlist extension routes to DecodeRoute.raw', () {
      for (final ext in kRawExtensions) {
        expect(
          decodeRouteForPath('/samples/photo.$ext'),
          DecodeRoute.raw,
          reason: 'extension .$ext must route generic',
        );
        expect(
          decodeRouteForPath('/samples/photo.${ext.toUpperCase()}'),
          DecodeRoute.raw,
          reason: 'uppercase .$ext must route generic',
        );
      }
    });

    test('dng routes to the existing DNG entry', () {
      expect(decodeRouteForPath('a.dng'), DecodeRoute.dng);
      expect(decodeRouteForPath('A.DNG'), DecodeRoute.dng);
    });

    test('anything else is unsupported', () {
      expect(decodeRouteForPath('a.txt'), DecodeRoute.unsupported);
      expect(decodeRouteForPath('a.jpg'), DecodeRoute.unsupported);
      expect(decodeRouteForPath('noext'), DecodeRoute.unsupported);
      expect(decodeRouteForPath('trailing.'), DecodeRoute.unsupported);
      expect(decodeRouteForPath('/a/b.dng/file'), DecodeRoute.unsupported);
    });
  });
}
