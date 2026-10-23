"""Unit tests for native/scripts/ci/minruntime.py (WI-16b).

Fake tool outputs only (no real readelf/read_min_runtime.py/assert_min_
runtime_matches_declared.py execution). Source-kind dispatch is exercised
through `targets.spec`, never through a platform-name branch in this
module.
"""

from __future__ import annotations

import io
import os
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

from .. import minruntime
from .. import run as run_module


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


class MinRuntimeTests(unittest.TestCase):
    def setUp(self):
        import tempfile

        self._tmpdir = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmpdir.cleanup)

    def _tmp(self):
        return self._tmpdir.name

    def _stage_dylibs(self, root, names):
        staged = Path(root) / "artifacts" / "native"
        staged.mkdir(parents=True, exist_ok=True)
        for n in names:
            (staged / n).write_bytes(b"")
        return staged

    # ---- C-G9 arch enforcement -----------------------------------------

    # ---- data-driven dispatch, not platform-name branches ---------------

    # ---- C-G4 item 2: read RC is echoed but never gated ------------------

    def test_drift_failure_returns_nonzero_no_error_line(self):
        def fake(argv, cwd=None, env=None):
            joined = " ".join(map(str, argv))
            if "read_min_runtime.py" in joined:
                return _fake_run_result(returncode=0, stdout="MIN_RUNTIME_linux=2.36\n")
            if "assert_min_runtime_matches_declared.py" in joined:
                return _fake_run_result(returncode=1, stdout="", stderr="error: measured != declared\n")
            if "readelf" in joined:
                return _fake_run_result(returncode=0, stdout="Symbol table ...\n")
            raise AssertionError(argv)

        with mock.patch.object(run_module, "run", side_effect=fake), _Cwd(self._tmp()):
            rc, out, err = _run_captured(minruntime.min_runtime, "linux")
        self.assertEqual(rc, 1)
        self.assertNotIn("::error::", out)
        self.assertNotIn("::error::", err)

    # ---- windows/macos "binary" source kind: staged path, not build dir --

    # ---- golden emission -------------------------------------------------


if __name__ == "__main__":
    unittest.main()
