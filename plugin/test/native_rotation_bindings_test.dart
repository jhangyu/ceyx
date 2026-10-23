import 'package:flutter_test/flutter_test.dart';

import 'package:ceyx/src/dng_decoder_service.dart';

/// Native-rotation spec Task 3 (native-rotation-spec.md §1.3/§1.4,
/// native-rotation-contract.md) — Dart bindings + decoder-service unit tests.
///
/// AC-3.3: the extent-consistency self-verification rule (AMENDED by
/// productionization plan Task 9, reconciliation 2/3: the scratch-degrade
/// fallback that used to make "unswapped extent" a benign signal is deleted,
/// so this rule now throws [CeyxOrientationContractException] instead of
/// reporting `appliedOrientation == 1` in that case; with no reference to
/// verify against it trusts the success code and reports the request).
///
/// AC-3.4 (dart analyze 0 issues) is verified out-of-band by the test runner,
/// not inside this file.
void main() {
  group('AC-3.3: extent-consistency self-verification', () {
    // Calls DngDecoderService.selfVerifiedAppliedOrientation DIRECTLY — the
    // exact @visibleForTesting static decodeIntoPointerOriented uses in
    // production — rather than a re-derived copy of its logic, so this test
    // cannot go green while production logic drifts (round-2 review finding).
    test('transposing orientation with swapped extent reports the request', () {
      final applied = DngDecoderService.selfVerifiedAppliedOrientation(
        requested: 6,
        width: 480, // probe was 640x480 -> swapped to 480x640
        height: 640,
        probedWidth: 640,
        probedHeight: 480,
      );
      expect(applied, 6);
    });

    test(
      'transposing orientation that came back UNSWAPPED now raises a '
      'contract error instead of silently reporting 1 (productionization '
      'plan Task 9, reconciliation 2/3: the scratch-degrade fallback that '
      'used to make this a benign signal is gone, so an unswapped extent on '
      'a transposing request means the kernel silently failed to orient)',
      () {
        expect(
          () => DngDecoderService.selfVerifiedAppliedOrientation(
            requested: 6,
            width: 640, // NOT swapped vs. the reference -> contract violation
            height: 480,
            probedWidth: 640,
            probedHeight: 480,
          ),
          throwsA(isA<CeyxOrientationContractException>()),
        );
      },
    );

    test('transposing orientation with no unoriented reference to compare '
        'against (probedWidth/probedHeight both null) trusts the success code '
        'and reports the request — the old conservative "cannot verify -> '
        'report 1" no longer applies once the fallback it was guarding '
        'against is deleted', () {
      final applied = DngDecoderService.selfVerifiedAppliedOrientation(
        requested: 7,
        width: 480,
        height: 640,
        probedWidth: null,
        probedHeight: null,
      );
      expect(applied, 7);
    });

    test('KNOWN LIMITATION: a SQUARE probed frame reports the request even '
        'though a genuine swap and a silent scratch-exhaustion degrade '
        '(spec Task 2 AC-2.6) produce an IDENTICAL extent and are therefore '
        'indistinguishable here. This is spec-exact and deliberate: treating '
        'a square probe as "unverifiable -> report 1" was tried and reverted '
        '(round-2 fix cycle 2) because it double-rotates every ORDINARY '
        '(non-degraded) square-frame transposing decode, which is a '
        'deterministic wrong answer on the common path — worse than the '
        'rare misreport on an actually-degraded square frame this documents. '
        'PARKED fix: an explicit native degradation signal (Task 2 does not '
        'currently expose one); a process-global flag is racy under '
        'concurrent pool workers and needs a per-call design.', () {
      final applied = DngDecoderService.selfVerifiedAppliedOrientation(
        requested: 6,
        width: 512,
        height: 512,
        probedWidth: 512,
        probedHeight: 512,
      );
      expect(applied, 6);
    });

    test('non-transposing orientation reports the request unconditionally', () {
      final applied = DngDecoderService.selfVerifiedAppliedOrientation(
        requested: 3,
        width: 640,
        height: 480,
        probedWidth: 640,
        probedHeight: 480,
      );
      expect(applied, 3);
    });
  });
}
