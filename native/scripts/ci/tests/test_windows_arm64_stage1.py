"""windows-arm64 leg (R-9): assert_vs_component + cross_stage1."""
from __future__ import annotations

import io
import os
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

from .. import run as run_module
from .. import windows_toolchain as wt


def _res(rc=0, out=""):
    return run_module.RunResult(argv=[], returncode=rc, stdout=out, stderr="")


class _Cwd:
    def __enter__(self):
        self.old = os.getcwd()
        self.tmp = tempfile.mkdtemp()
        os.chdir(self.tmp)
        return Path(self.tmp)

    def __exit__(self, *_):
        os.chdir(self.old)


def _cap(fn, *a):
    out, err = io.StringIO(), io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = fn(*a)
    return rc, out.getvalue(), err.getvalue()


class AssertVsComponent(unittest.TestCase):

    def test_empty_answer_is_a_failure_even_with_rc0(self):
        # vswhere exits 0 with no output when nothing matches -requires.
        with _Cwd(), mock.patch.object(run_module, "run", return_value=_res(0, "")):
            rc, _, err = _cap(wt.assert_vs_component, "Microsoft.VisualStudio.Component.VC.Tools.ARM64")
        self.assertEqual(rc, 1)
        self.assertIn("no Visual Studio instance provides", err)


class CrossStage1(unittest.TestCase):

    def test_green_build_with_empty_aot_dir_is_red(self):
        with _Cwd(), mock.patch.object(run_module, "run", return_value=_res(0, "")):
            rc, _, err = _cap(wt.cross_stage1, "hostgen", "arm-64-windows")
        self.assertEqual(rc, 1)
        self.assertIn("is empty", err)


if __name__ == "__main__":
    unittest.main()
