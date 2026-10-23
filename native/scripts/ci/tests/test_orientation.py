"""Unit tests for native/scripts/ci/orientation.py (WI-10).

Fake tool outputs only (no real strings/nm/cmake/probe execution). Android
is its own algorithm (`_android_scan`), not a variant of the linux/windows
`_strings_scan` -- tested separately throughout, never assumed identical
(RULING, lead3-pyci-opus, 2026-09-13, see module docstring).
"""

from __future__ import annotations

import io
import os
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

from .. import orientation
from .. import run as run_module

_LINUX_SO = "native/build-linux/libdng_decoder_native.so"
_ANDROID_SO = "native/build-android/libdng_decoder_native.so"


def _fake_run_result(returncode=0, stdout="", stderr=""):
    return run_module.RunResult(argv=[], returncode=returncode, stdout=stdout, stderr=stderr)


class _Cwd:
    def __init__(self, path):
        self._path = str(path)
        self._old = os.getcwd()

    def __enter__(self):
        self._old = os.getcwd()
        os.chdir(self._path)
        return self._path

    def __exit__(self, *_exc):
        os.chdir(self._old)


def _run_captured(func, *args, **kwargs):
    out, err = io.StringIO(), io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = func(*args, **kwargs)
    return rc, out.getvalue(), err.getvalue()


class OrientationTests(unittest.TestCase):
    def setUp(self):
        import tempfile

        self._tmpdir = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmpdir.cleanup)
        # Refactor T3: _android_scan now resolves llvm-nm via ndk_tool; these
        # tests fake the NDK at "/opt/ndk", so fake the resolver too.
        ndk_patch = mock.patch.object(
            orientation, "ndk_tool",
            return_value=Path("/opt/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm"),
        )
        ndk_patch.start()
        self.addCleanup(ndk_patch.stop)

    def _tmp(self):
        return self._tmpdir.name

    # ---- linux/windows shared shape (_strings_scan) --------------------

    def test_missing_symbol_names_all_missing(self):
        """Red: missing suffix order is symbols first, then coefficients."""
        text = "orient_a_x\norient_b_x\n"  # symbol + 4 coeffs missing

        def fake(argv, cwd=None, env=None):
            return _fake_run_result(returncode=0, stdout=text)

        with mock.patch.object(orientation, "shutil") as fake_shutil, \
             mock.patch.object(run_module, "run", side_effect=fake), \
             _Cwd(self._tmp()):
            fake_shutil.which.side_effect = lambda name: f"/usr/bin/{name}" if name == "llvm-strings" else None
            rc, out, err = _run_captured(orientation._strings_scan, "linux", _LINUX_SO, "so_strings.txt")
        self.assertEqual(rc, 1)
        self.assertIn(
            "missing fused-orientation signal(s) in "
            f"{_LINUX_SO}: symbol:dng_render_stage4_split string:orient_c_x string:orient_a_y "
            "string:orient_b_y string:orient_c_y —",
            err,
        )

    def test_whole_line_match_not_substring(self):
        """Linux/windows (and the coefficient check on every platform, incl.
        Android): a strings file containing `xxorient_a_xyy` (substring, not
        an exact line) must FAIL -- a substring match would weaken the
        check. Does NOT apply to Android's SYMBOL check -- see
        test_android_symbol_check_is_substring_ported_as_is."""
        text = "dng_render_stage4_split\nxxorient_a_xyy\norient_b_x\norient_c_x\norient_a_y\norient_b_y\norient_c_y\n"

        def fake(argv, cwd=None, env=None):
            return _fake_run_result(returncode=0, stdout=text)

        with mock.patch.object(orientation, "shutil") as fake_shutil, \
             mock.patch.object(run_module, "run", side_effect=fake), \
             _Cwd(self._tmp()):
            fake_shutil.which.side_effect = lambda name: f"/usr/bin/{name}" if name == "llvm-strings" else None
            rc, out, err = _run_captured(orientation._strings_scan, "linux", _LINUX_SO, "so_strings.txt")
        self.assertEqual(rc, 1, "xxorient_a_xyy must not satisfy orient_a_x")
        self.assertIn("string:orient_a_x", err)

    # ---- android (_android_scan: its own algorithm) ---------------------

    def test_android_missing_signals_use_android_wording(self):
        nm_text = "0000000000001234 T some_unrelated_symbol\n"
        strings_text = "orient_a_x\n"  # 5 coeffs missing

        def fake(argv, cwd=None, env=None):
            joined = " ".join(map(str, argv))
            if "llvm-nm" in joined:
                return _fake_run_result(returncode=0, stdout=nm_text)
            if argv[0] == "strings":
                return _fake_run_result(returncode=0, stdout=strings_text)
            raise AssertionError(f"unexpected argv: {argv}")

        with mock.patch.object(run_module, "run", side_effect=fake), _Cwd(self._tmp()):
            rc, out, err = _run_captured(orientation._android_scan, _ANDROID_SO, "android_so_strings.txt", "/opt/ndk")
        self.assertEqual(rc, 1)
        self.assertIn("NM_RC=0 STRINGS_RC=0", out)
        self.assertIn("symbol:dng_render_stage4", err)
        self.assertIn("symbol:dng_render_stage4_split", err)

    def test_android_tool_failure_error_names_both_tools(self):
        def fake(argv, cwd=None, env=None):
            joined = " ".join(map(str, argv))
            if "llvm-nm" in joined:
                return _fake_run_result(returncode=1, stdout="", stderr="not found\n")
            return _fake_run_result(returncode=0, stdout="orient_a_x\n")

        with mock.patch.object(run_module, "run", side_effect=fake), _Cwd(self._tmp()):
            rc, out, err = _run_captured(orientation._android_scan, _ANDROID_SO, "android_so_strings.txt", "/opt/ndk")
        self.assertEqual(rc, 1)
        self.assertIn(
            f"::error::llvm-nm or strings failed reading {_ANDROID_SO}; capability is "
            "UNVERIFIED, refusing to publish.",
            err,
        )

    # ---- macOS (compiled probe) ------------------------------------------

    def test_macos_probe_failure_returns_1(self):
        """C-G4 item 3, PORTED AS-IS: exit literal 1 on failure, not the
        probe's own (possibly informative) nonzero rc."""

        def fake(argv, cwd=None, env=None):
            if argv[0] == "cmake":
                return _fake_run_result(returncode=0, stdout="Build complete\n")
            return _fake_run_result(returncode=17, stdout="PROBE_RESULT=missing:dng_render_stage4_metadata\n")

        with mock.patch.object(run_module, "run", side_effect=fake), _Cwd(self._tmp()):
            rc, out, err = _run_captured(
                orientation._compiled_probe, "macos", "/tmp_build/arm64/libdng_decoder_native.dylib"
            )
        self.assertEqual(rc, 1, "the wrapper must return 1, not the probe's rc=17")
        self.assertIn("ORIENT_CAPABILITY_PROBE_RC=17", out)
        self.assertIn("does not export the fused-orientation kernel(s)", err)


if __name__ == "__main__":
    unittest.main()
