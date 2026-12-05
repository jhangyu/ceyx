/// Extension-based decode routing for the Dart layer.
///
/// IMPORTANT — this list is NOT a mirror of a native list. The native router
/// `native/src/raw_file_router.cpp` decides DNG vs generic by
/// probing magic bytes (`raw_probe_bytes`), and holds no extension table at
/// all. This const is the app-level PRE-FILTER: it decides which FFI entry
/// point Dart calls and which files the picker offers. The authoritative
/// route decision stays native.
///
/// Whenever a new container is added to the native generic route, add its
/// extension here too — otherwise the format decodes natively but is
/// unreachable from the app.
///
/// PURE-DART RULE: this file is reached by `package:ceyx/supported_formats.dart`,
/// which plain-Dart tools import. It must hold no `package:` import, no
/// `dart:ui` import and no conditional directive (`if (`). The check is
/// `PURE_DART_PUBLIC_LIBRARIES` in `native/tests/check_pure_dart_libraries.py`.
library;

/// Generic-RAW extensions handled by the native RAW route.
///
/// 'x3f' added in Phase 19 alongside the native router's FOVb magic
/// (`raw_file_router.cpp`, P19 Task 4) — Foveon X3F.
const List<String> kRawExtensions = <String>[
  'arw',
  'cr3',
  'nef',
  'raf',
  'rw2',
  'orf',
  'pef',
  'srw',
  'x3f',
];

/// Everything the decoder service accepts: DNG plus the generic RAW list.
const List<String> kSupportedDecodeExtensions = <String>[
  'dng',
  ...kRawExtensions,
];

/// Which native entry point a path resolves to.
enum DecodeRoute {
  /// the native DNG route.
  dng,

  /// the native generic-RAW route.
  raw,

  /// No native entry point accepts this file.
  unsupported,
}

/// Lowercased extension of [filePath] without the leading dot.
///
/// Returns `''` when the last path segment has no dot, ends with a dot, or is
/// empty. Both `/` and `\` are treated as separators so Windows paths behave.
String decodeExtensionOf(String filePath) {
  var start = 0;
  for (var i = filePath.length - 1; i >= 0; i--) {
    final c = filePath[i];
    if (c == '/' || c == '\\') {
      start = i + 1;
      break;
    }
  }
  final basename = filePath.substring(start);
  final dot = basename.lastIndexOf('.');
  if (dot < 0 || dot == basename.length - 1) return '';
  return basename.substring(dot + 1).toLowerCase();
}

/// Classify [filePath] by extension. Never throws.
DecodeRoute decodeRouteForPath(String filePath) {
  final ext = decodeExtensionOf(filePath);
  if (ext == 'dng') return DecodeRoute.dng;
  if (kRawExtensions.contains(ext)) return DecodeRoute.raw;
  return DecodeRoute.unsupported;
}
