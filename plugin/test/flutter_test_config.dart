// The shared explicit-release teardown. `flutter test` wraps every test file
// under test/ (and the group entries in test/groups/) in [testExecutable], so
// every test ends with this check without opting in.
import 'dart:async';

import 'package:ceyx/src/display_surface.dart';
import 'package:ceyx/src/native_buffer_pool.dart';
import 'package:flutter_test/flutter_test.dart';

Future<void> testExecutable(FutureOr<void> Function() testMain) async {
  tearDown(expectExplicitReleases);
  await testMain();
}

/// Fails the running test when a pool buffer is still checked out, the pool's
/// GC safety net reclaimed a buffer, or a display surface was not disposed.
/// Each message names the buffer or surface (and the acquiring site).
void expectExplicitReleases() {
  final defects = <String>[
    ...CeyxNativeBufferPool.debugTakeReleaseDefects(),
    for (final surface in CeyxDisplaySurface.debugLiveSurfaces)
      if (_reportedSurfaces.add(surface)) 'display surface not disposed: $surface',
  ];
  if (defects.isNotEmpty) {
    fail('explicit release missing at test end:\n${defects.join('\n')}');
  }
}

/// Live surfaces already reported, so one leak fails one test.
final Set<CeyxDisplaySurface> _reportedSurfaces = <CeyxDisplaySurface>{};
