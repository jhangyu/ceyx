import 'dart:io';

import 'package:ceyx/src/dng_bindings.dart';
import 'package:ceyx/src/native_buffer_pool.dart';
import 'package:flutter_test/flutter_test.dart';
import 'support/native_fixtures.dart';

/// R4 (gpu-copy-elimination campaign), Round 4 acceptance item 1: every
/// POOLED allocation must satisfy `address % 16384 == 0 && capacity % 16384
/// == 0` — the same alignment probe `ceyxDecodeIntoPrepare`
/// (native/src/ffi/ceyx_decode_into_ffi.cpp) checks before engaging the C2
/// zero-copy wrap.
///
/// Loads the REAL freshly-built dylib (never the vendored
/// plugin/macos/Libraries copy, which is not guaranteed to include this
/// round's native additions). A missing build fails the dylib group.
///
/// flutter test runs with cwd == package root (plugin/), so paths below are
/// resolved relative to Directory.current.
void main() {
  const int alignmentBytes = 16384;

  final dylibPath = File(builtDylibPath).absolute.path;

  setUp(() {
    CeyxNativeBufferPool.debugNativeBindingsOverride = null;
    CeyxNativeBufferPool.debugResetNativeBindingsCache();
    final bindings = DngNativeBindings.fromPath(dylibPath);
    CeyxNativeBufferPool.debugNativeBindingsOverride = bindings;
  });

  tearDown(() {
    CeyxNativeBufferPool.debugNativeBindingsOverride = null;
    CeyxNativeBufferPool.debugResetNativeBindingsCache();
  });

  test('AC1: a pooled allocation is page-aligned on both pointer and capacity, '
      'for a size that is NOT itself a multiple of the page size', () async {
    final pool = CeyxNativeBufferPool(maxBuffers: 2);
    addTearDown(pool.debugDisposeIdle);

    // Deliberately not a multiple of 16384, so a pass here proves the pool
    // rounds UP rather than merely being lucky.
    const requested = 97 * 1024 * 1024 + 37;
    final buffer = await pool.acquire(requested);
    addTearDown(() => pool.release(buffer));

    expect(
      buffer.address % alignmentBytes,
      0,
      reason: 'pointer must be a page-alignment multiple',
    );
    expect(
      buffer.capacity % alignmentBytes,
      0,
      reason: 'capacity must be a page-alignment multiple',
    );
    expect(
      buffer.capacity,
      greaterThanOrEqualTo(requested),
      reason: 'rounding up must never under-serve the request',
    );
    expect(buffer.alignedAllocated, isTrue);
  });
}
