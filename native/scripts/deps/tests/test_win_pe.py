"""Tests for win_pe.py -- every one runs on macOS/Linux (spec §8.1).

Each assertion helper is demonstrated RED as well as green -- a check that
has never been seen to fail is not evidence (project convention, spec §5).
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

# Imported through the PACKAGE (`deps.win_pe`), not flat (`win_pe`). A flat
# import only resolves when something else has already put deps/ on sys.path,
# which made this file's collection depend on TEST ORDER: it passed in a
# whole-suite run and failed when run on its own. An order-dependent green is
# indistinguishable from a real one right up until CI runs the file alone.
from deps.win_pe import PeAssertionFailed, assert_absent, run_with_fallback

# A realistic dumpbin -exports fragment for heif.dll (trimmed).
DUMPBIN_EXPORTS = """Microsoft (R) COFF/PE Dumper Version 14.44
Dump of file heif.dll

File Type: DLL

  Section contains the following exports for heif.dll

    ordinal hint RVA      name

          1    0 0002B1F0 heif_check_filetype
          2    1 0002B210 heif_context_alloc
          3    2 0002B230 heif_decode_image
          4    3 0002B250 heif_decode_image_handle
          5    4 0002B270 heif_get_version
"""

# The same DLL's import table.

# A PE whose export table could not be read / exports nothing.


class TestContaminationScan(unittest.TestCase):
    def test_green_when_clean(self) -> None:
        assert_absent(DUMPBIN_EXPORTS, "x265", where="heif.dll", why="GPL-2.0")

    def test_red_fires_on_presence(self) -> None:
        """The direction that silently never fired in the shell original."""
        tainted = DUMPBIN_EXPORTS + "          6    5 0002B290 x265_encoder_open\n"
        with self.assertRaises(PeAssertionFailed):
            assert_absent(tainted, "x265", where="heif.dll", why="GPL-2.0 contamination")


class RunWithFallbackTests(unittest.TestCase):
    """Refactor T4: the one dumpbin -> LLVM-tool decision primitive."""

    @staticmethod
    def _runner(outcomes):
        calls = []

        def runner(argv):
            calls.append(argv)
            return outcomes[argv[0]]

        return runner, calls

    def test_primary_ok_never_runs_fallback(self) -> None:
        runner, calls = self._runner({"a": (0, "A"), "b": (0, "B")})
        attempts, text = run_with_fallback(["a", "-x"], ["b"], runner)
        self.assertEqual(calls, [["a", "-x"]])
        self.assertEqual(attempts, [(["a", "-x"], 0, "A")])
        self.assertEqual(text, "A")

    def test_primary_failure_runs_fallback(self) -> None:
        runner, calls = self._runner({"a": (1, "A-err"), "b": (0, "B")})
        attempts, text = run_with_fallback(["a"], ["b"], runner)
        self.assertEqual(calls, [["a"], ["b"]])
        self.assertEqual([rc for _argv, rc, _text in attempts], [1, 0])
        self.assertEqual(text, "B")

    def test_primary_not_runnable_runs_fallback(self) -> None:
        runner, _calls = self._runner({"a": (None, "no such file"), "b": (0, "B")})
        attempts, text = run_with_fallback(["a"], ["b"], runner)
        self.assertEqual([rc for _argv, rc, _text in attempts], [None, 0])
        self.assertEqual(text, "B")

    def test_both_fail_returns_last_attempt_text(self) -> None:
        runner, _calls = self._runner({"a": (1, "A-err"), "b": (2, "B-err")})
        attempts, text = run_with_fallback(["a"], ["b"], runner)
        self.assertEqual([rc for _argv, rc, _text in attempts], [1, 2])
        self.assertEqual(text, "B-err")


if __name__ == "__main__":
    unittest.main()
