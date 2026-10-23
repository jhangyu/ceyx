// T12.0 (mem8 v3, Phase P0) — the FROZEN format contract's shape.
//
// These are shape tests, not behaviour tests: T12.0 ships declarations only.
// Their job is to make an accidental drift in the frozen shape fail loudly,
// because four tasks in two repos and two languages encode this shape
// (T12 kernel arms, T13 converter, T14 binding, T15a Halcyon seam).
//
// Both checks read the OTHER side from disk and compare mechanically rather
// than restating it — a mirror asserted against a hand-copied literal is a
// second source of truth, which is the drift it is supposed to catch.
import 'dart:io';

import 'package:flutter_test/flutter_test.dart';

import 'package:ceyx/src/codec_format.dart';

/// Repo-relative from `plugin/`, which is `flutter test`'s cwd here.
File _repoFile(String relative) {
  final direct = File(relative);
  if (direct.existsSync()) return direct;
  return File('plugin/$relative'.replaceFirst('plugin/../', ''));
}

void main() {
  test('CeyxOutputFormat mirrors enum CeyxOutputFormat in raw_ffi_api.h', () {
    final header = _repoFile('../native/include/raw_ffi_api.h');
    expect(
      header.existsSync(),
      isTrue,
      reason: 'contract header not found at ${header.absolute.path}',
    );
    final text = header.readAsStringSync();

    final block = RegExp(
      r'enum\s+CeyxOutputFormat\s*\{(.*?)\}',
      dotAll: true,
    ).firstMatch(text);
    expect(
      block,
      isNotNull,
      reason: 'enum CeyxOutputFormat is absent from raw_ffi_api.h',
    );

    // `kCeyxOutputFormatRgba8 = 0` -> ('Rgba8', 0), in declaration order.
    final native = <String, int>{};
    for (final m in RegExp(
      r'kCeyxOutputFormat(\w+)\s*=\s*(-?\d+)',
    ).allMatches(block!.group(1)!)) {
      native[m.group(1)!.toLowerCase()] = int.parse(m.group(2)!);
    }

    final dart = {
      for (final v in CeyxOutputFormat.values) v.name.toLowerCase(): v.value,
    };

    // Same names, same values, same count — an enumerator added on one side
    // only, or renumbered on either side, fails here.
    expect(dart, equals(native));
    expect(
      native.keys.toList(),
      equals(dart.keys.toList()),
      reason: 'declaration order must match; values are append-only',
    );
    expect(
      CeyxOutputFormat.rgba8.value,
      0,
      reason: 'R-B: rgba8 is enumerator 0 and stays the C-side default',
    );
  });

  test('ceyxOutputFormatByteCount implements the raw_ffi_api.h layout', () {
    // Literals, deliberately not recomputed with the expression under test.
    // Planes start at 256-byte multiples and the total rounds up to one.
    expect(ceyxOutputFormatByteCount(CeyxOutputFormat.rgba8, 4, 4), 64);
    expect(ceyxOutputFormatByteCount(CeyxOutputFormat.yuv420, 4, 4), 768);
    expect(ceyxYuv420PlaneOffsets(3, 3), [0, 256, 512]);
    // ODD extent: ceil(w/2) chroma gives Cb 24244736, chroma 3013*2012 =
    // 6062156, Cr 30307072, total align(36369228) = 36369408; a naive w/2
    // (3012 wide) gives 36365312. An under-count here is a heap overrun,
    // not a miscount.
    expect(ceyxYuv420PlaneOffsets(6025, 4024), [0, 24244736, 30307072]);
    expect(
      ceyxOutputFormatByteCount(CeyxOutputFormat.yuv420, 6025, 4024),
      36369408,
    );
    expect(
      () => ceyxOutputFormatByteCount(CeyxOutputFormat.yuv420, 0, 4),
      throwsArgumentError,
    );
  });
}
