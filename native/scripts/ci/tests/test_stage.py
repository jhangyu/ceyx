"""Unit tests for native/scripts/ci/stage.py (WI-8)."""

from __future__ import annotations

import io
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))  # native/scripts/

from ci import stage  # noqa: E402


def _emit(fn, *args, **kwargs):
    out, err = io.StringIO(), io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = fn(*args, **kwargs)
    return rc, out.getvalue(), err.getvalue()


class TestStage(unittest.TestCase):
    """``stage()`` -- copies declared files into <artifact_dir>/native."""

    def _dirs(self):
        base = Path(tempfile.mkdtemp())
        native_dir = base / "native"
        (native_dir / "build-linux").mkdir(parents=True)
        artifact_dir = base / "artifacts"
        return native_dir, artifact_dir

    def test_missing_declared_source_fails(self) -> None:
        native_dir, artifact_dir = self._dirs()
        (native_dir / "build-linux" / "libdng_decoder_native.so").write_bytes(b"\x7fELF")
        # libheif.so.1 declared but never produced by the build.
        with mock.patch.object(
            stage, "declared_names", lambda p, a=None: ["libdng_decoder_native.so", "libheif.so.1"]
        ):
            rc, out, err = _emit(stage.stage, "linux", str(artifact_dir), str(native_dir))
        self.assertEqual(rc, 1)
        self.assertIn("::error::declared shipped file 'libheif.so.1' is missing from", err)
        self.assertFalse((artifact_dir / "native" / "libheif.so.1").exists())


class TestAssertStagedGroup(unittest.TestCase):
    """``assert_staged_group()`` -- the atomic-group completeness gate."""

    def _staged(self, names):
        d = Path(tempfile.mkdtemp())
        native = d / "artifacts" / "native"
        native.mkdir(parents=True)
        for name in names:
            (native / name).write_bytes(b"\x7fELF")
        return d / "artifacts"

    def test_shared_lib_count_zero_errors(self) -> None:
        artifact_dir = self._staged([])
        with mock.patch.object(stage, "declared_names", lambda p, a=None: ["libdng_decoder_native.so"]):
            rc, out, err = _emit(stage.assert_staged_group, "linux", str(artifact_dir))
        self.assertEqual(rc, 1)
        self.assertIn("SHARED_LIB_COUNT=0", out)
        self.assertIn("::error::No libdng_decoder_native*.so found in", err)

    def test_missing_declared_file_is_a_mismatch(self) -> None:
        artifact_dir = self._staged(["libdng_decoder_native.so"])
        with mock.patch.object(
            stage, "declared_names", lambda p, a=None: ["libdng_decoder_native.so", "libheif.so.1"]
        ):
            rc, out, err = _emit(stage.assert_staged_group, "linux", str(artifact_dir))
        self.assertEqual(rc, 1)
        self.assertIn(
            "::error::Linux staged set does not match the shipped_files.toml declaration.", err
        )

    def test_extra_undeclared_so_is_a_mismatch(self) -> None:
        """The 2026-09-01 incident's direction: an UNDECLARED extra shared
        object staged alongside the declared set must fail the group gate,
        not merely a missing declared file."""
        artifact_dir = self._staged(["libdng_decoder_native.so", "libextra.so"])
        with mock.patch.object(stage, "declared_names", lambda p, a=None: ["libdng_decoder_native.so"]):
            rc, out, err = _emit(stage.assert_staged_group, "linux", str(artifact_dir))
        self.assertEqual(rc, 1)
        self.assertIn(
            "::error::Linux staged set does not match the shipped_files.toml declaration.", err
        )


class TestStageWindows(unittest.TestCase):
    """``stage_windows()`` -- 4 required files hard-fail, 5th (.lib) optional."""

    def _dirs(self):
        base = Path(tempfile.mkdtemp())
        source_dir = base / "native" / "build-windows"
        source_dir.mkdir(parents=True)
        artifact_dir = base / "artifacts"
        return source_dir, artifact_dir

    _REQUIRED = ("dng_decoder_native.dll", "heif.dll", "libde265.dll", "libomp140.x86_64.dll")

    def test_missing_required_file_fails(self) -> None:
        source_dir, artifact_dir = self._dirs()
        (source_dir / "dng_decoder_native.dll").write_bytes(b"MZ")
        # heif.dll declared but never produced by the build.
        with mock.patch.object(stage, "declared_names", lambda p, a=None: ["dng_decoder_native.dll", "heif.dll"]):
            rc, _, err = _emit(stage.stage_windows, str(source_dir), str(artifact_dir), "x86_64")
        self.assertEqual(rc, 1)
        self.assertIn("::error::declared shipped file 'heif.dll' is missing from", err)


class TestAssertStagedGroupWindows(unittest.TestCase):
    """``assert_staged_group_windows()`` -- *.dll-only symmetric compare, the
    .lib import library is excluded from both sets."""

    def _staged(self, names):
        d = Path(tempfile.mkdtemp())
        native = d / "artifacts" / "native"
        native.mkdir(parents=True)
        for name in names:
            (native / name).write_bytes(b"MZ")
        return d / "artifacts"

    def test_missing_dll_is_a_mismatch(self) -> None:
        artifact_dir = self._staged(["dng_decoder_native.dll"])
        with mock.patch.object(
            stage, "declared_names", lambda p, a=None: ["dng_decoder_native.dll", "heif.dll"]
        ):
            rc, _, err = _emit(stage.assert_staged_group_windows, str(artifact_dir), "x86_64")
        self.assertEqual(rc, 1)
        self.assertIn(
            "::error::staged Windows DLL set does not match native/deps/shipped_files.toml's "
            "declaration",
            err,
        )


class TestStageMacos(unittest.TestCase):
    """``stage_macos()`` -- copy-only, no arch/reachability/rpath gates
    (those belong to verify_artifact.py, ruling 1)."""

    def _dirs(self):
        base = Path(tempfile.mkdtemp())
        native_dylib_dir = base / "build-macos-arm64"
        native_dylib_dir.mkdir(parents=True)
        artifact_dir = base / "artifacts"
        return native_dylib_dir, artifact_dir

    def test_missing_companion_fails(self) -> None:
        native_dylib_dir, artifact_dir = self._dirs()
        dylib = native_dylib_dir / "libdng_decoder_native.dylib"
        dylib.write_bytes(b"\xcf\xfa\xed\xfe")
        # libheif.1.dylib never produced by the build.
        rc, _, err = _emit(
            stage.stage_macos, str(dylib), ["libheif.1.dylib"], str(artifact_dir)
        )
        self.assertEqual(rc, 1)
        self.assertIn(
            "::error::expected companion dylib libheif.1.dylib not found in", err
        )
        self.assertFalse((artifact_dir / "native" / "libheif.1.dylib").exists())


class TestAssertStagedGroupAndroid(unittest.TestCase):
    """``assert_staged_group_android()`` -- asymmetric completeness: required
    companions present, decoder nonzero, NO undeclared-extra detection."""

    def _staged(self, names):
        d = Path(tempfile.mkdtemp())
        native = d / "artifacts" / "native"
        native.mkdir(parents=True)
        for name in names:
            (native / name).write_bytes(b"\x7fELF")
        return d / "artifacts"

    def test_no_decoder_errors(self) -> None:
        artifact_dir = self._staged([])
        with mock.patch.object(stage, "declared_companions", lambda p: []):
            rc, _, err = _emit(stage.assert_staged_group_android, str(artifact_dir))
        self.assertEqual(rc, 1)
        self.assertIn("::error::No libdng_decoder_native*.so found in", err)

    def test_missing_companion_fails(self) -> None:
        artifact_dir = self._staged(["libdng_decoder_native.so"])
        with mock.patch.object(stage, "declared_companions", lambda p: ["libheif.so"]):
            rc, _, err = _emit(stage.assert_staged_group_android, str(artifact_dir))
        self.assertEqual(rc, 1)
        self.assertIn(
            "::error::missing required companion .so(s) in", err
        )
        self.assertIn("libheif.so", err)


if __name__ == "__main__":
    unittest.main()
