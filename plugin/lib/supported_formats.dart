/// The file formats Ceyx decodes, as plain Dart.
///
/// This library has no Flutter and no `dart:ui` in its import closure, so a
/// plain-Dart tool (a build script run with `dart run`) can import it.
/// `package:ceyx/ceyx.dart` re-exports it and is Flutter-only.
/// The closure rule is enforced by `native/tests/check_pure_dart_libraries.py`
/// (case `pure-dart-libraries` in `native/tests/run_tests.py`).
library;

export 'src/raw_route.dart'
    show
        DecodeRoute,
        decodeRouteForPath,
        decodeExtensionOf,
        kRawExtensions,
        kSupportedDecodeExtensions;
