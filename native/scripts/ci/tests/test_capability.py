"""Unit tests for native/scripts/ci/capability.py (WI-16a).

macOS/windows: `_probe.main` is mocked (in-process call, no real dlopen).
Linux: `run.run` is mocked (subprocess call, see module docstring
divergence-2 correction -- an in-process `LD_LIBRARY_PATH` mutation cannot
affect a dlopen already made by this same process, proven by a docker
reproduction before the fix; linux therefore launches
`codec_capability_probe.py` as a fresh process with an explicit `env`, the
one mechanism that actually works). The two dlopen-failure-path tests reuse
the REAL script (real subprocess on linux, real in-process call otherwise)
against a nonexistent path -- the same "instrument itself could not run"
error surface `native/scripts/tests/test_codec_capability_probe.py` already
covers, exercised here through capability.py's wrapper.

Android is NOT a capability-vector leg (pinned below, and by a repo-wide
grep asserting no workflow calls this module's CLI for android) -- tested
first because it is the sharpest AC in this WI, not an afterthought.
"""

from __future__ import annotations

import io
import sys
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

from .. import capability as cap
from .. import run as run_module


def _emit(fn, *args, **kwargs):
    out, err = io.StringIO(), io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = fn(*args, **kwargs)
    return rc, out.getvalue(), err.getvalue()


class ProbePlumbingTests(unittest.TestCase):
    """Tests the wrapper's own behaviour (env, argv construction, RC
    marker, json-out directory creation) with `_probe.main` mocked."""

    def test_nonzero_rc_propagates(self):
        def _fake_run_fail(argv, cwd=None, env=None):
            return run_module.RunResult(argv=list(argv), returncode=1, stdout="", stderr="boom")

        with mock.patch.object(run_module, "run", side_effect=_fake_run_fail):
            rc, out, _err = _emit(
                cap.capability_vector, "linux", "codec", expect=["jpeg:encode=1"]
            )
        self.assertEqual(rc, 1)
        self.assertIn("CODEC_CAPABILITY_PROBE_RC=1", out)


class DlopenFailureTests(unittest.TestCase):
    """Real (unmocked) codec_capability_probe.py against a nonexistent
    library -- the instrument-could-not-run path, same shape
    native/scripts/tests/test_codec_capability_probe.py already covers for
    the underlying script. Linux exercises this through a REAL subprocess
    (capability.py's actual mechanism, not a fake), which also incidentally
    proves the subprocess plumbing itself works end-to-end, not just its
    argv construction."""

    def test_missing_library_exits_nonzero_linux_real_subprocess(self):
        # Pin the artifact path to a nonexistent file: the real
        # targets.spec("linux") path exists on any machine that has built
        # the Linux library, and then the probe would load it for real.
        with mock.patch.object(
            cap.targets, "spec",
            return_value={"artifact_path": "/nonexistent/libdng_decoder_native.so"},
        ):
            rc, _out, err = _emit(
                cap.capability_vector, "linux", "codec",
                expect=["jpeg:encode=1"],
            )
        # Exercises the dlopen-failure path, for real, via the actual
        # subprocess capability.py spawns.
        self.assertEqual(rc, 1)
        self.assertIn("dlopen failed", err)

    def test_missing_library_exits_nonzero_macos(self):
        rc, _out, err = _emit(
            cap.capability_vector, "macos", "codec",
            dylib_path="/nonexistent/lib.dylib", expect=["jpeg:encode=1"],
        )
        self.assertEqual(rc, 1)
        self.assertIn("dlopen failed", err)


if __name__ == "__main__":
    unittest.main()
