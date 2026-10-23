"""Unit tests for native/scripts/ci/provision.py (push 8, WI-22)."""

from __future__ import annotations

import io
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

import sys

from .. import provision
from .. import run as run_module


def _fake_run_result(returncode=0, stdout="", stderr=""):
    return run_module.RunResult(argv=[], returncode=returncode, stdout=stdout, stderr=stderr)


def _run_captured(func, *args, **kwargs):
    out, err = io.StringIO(), io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = func(*args, **kwargs)
    return rc, out.getvalue(), err.getvalue()


class ProvisionTests(unittest.TestCase):
    def setUp(self):
        self._tmpdir = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmpdir.cleanup)
        self.tmp = Path(self._tmpdir.name)

    # ---- vcpkg_baseline ----------------------------------------------

    # ---- vcpkg_bootstrap ------------------------------------------------

    # ---- vcpkg_install ----------------------------------------------------

    # ---- assert_vcpkg_artefacts --------------------------------------------

    def test_assert_vcpkg_artefacts_missing_static_lib_fails(self):
        lib_dir = self.tmp / "vcpkg-installed" / "x64-linux-heif" / "lib"
        lib_dir.mkdir(parents=True)

        def fake(argv, cwd=None, env=None):
            return _fake_run_result(returncode=0, stdout="total 0\n")

        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "linux", "x64-linux-heif", str(self.tmp)
            )
        self.assertEqual(rc, 1)
        self.assertIn("FAIL: libwebp.a absent", out)

    def test_assert_vcpkg_artefacts_shared_lib_present_fails(self):
        lib_dir = self.tmp / "vcpkg-installed" / "x64-linux-heif" / "lib"
        lib_dir.mkdir(parents=True)
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libwebp.so.1").write_bytes(b"")

        def fake(argv, cwd=None, env=None):
            return _fake_run_result(returncode=0, stdout="total 0\n")

        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "linux", "x64-linux-heif", str(self.tmp)
            )
        self.assertEqual(rc, 1)
        self.assertIn("libwebp shared object(s) present", out)

    # ---- assert_vcpkg_artefacts (macOS) ------------------------------------
    # Three libraries, three different properties -- one negative test per
    # assertion, not per library, so a shared green can't hide a broken one.

    def _macos_lib_dir(self):
        lib_dir = self.tmp / "vcpkg-installed" / "arm64-osx-heif" / "lib"
        lib_dir.mkdir(parents=True)
        return lib_dir

    def _lipo_fake(self, archs_by_name):
        def fake(argv, cwd=None, env=None):
            if argv[0] == "lipo":
                name = Path(argv[-1]).name
                return _fake_run_result(returncode=0, stdout=archs_by_name.get(name, ""))
            return _fake_run_result(returncode=0, stdout="total 0\n")

        return fake

    def test_assert_vcpkg_artefacts_macos_libwebp_dylib_present_fails(self):
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libwebp.1.dylib").write_bytes(b"")
        (lib_dir / "libde265.dylib").write_bytes(b"")
        (lib_dir / "libaom.a").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "arm64", "libde265.dylib": "arm64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("libwebp dylib(s) present", out)

    def test_assert_vcpkg_artefacts_macos_libwebp_wrong_arch_fails(self):
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libde265.dylib").write_bytes(b"")
        (lib_dir / "libaom.a").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "x86_64", "libde265.dylib": "arm64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("libwebp.a archs 'x86_64' do not include arm64", out)

    def test_assert_vcpkg_artefacts_macos_libde265_not_shared_fails(self):
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libaom.a").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "arm64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("no libde265 dylib", out)
        self.assertIn("A5.2", out)

    def test_assert_vcpkg_artefacts_macos_libde265_still_static_fails(self):
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libde265.dylib").write_bytes(b"")
        (lib_dir / "libde265.a").write_bytes(b"")
        (lib_dir / "libaom.a").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "arm64", "libde265.dylib": "arm64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("libde265.a present", out)
        self.assertIn("A5.2", out)

    def test_assert_vcpkg_artefacts_macos_libde265_wrong_arch_fails(self):
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libde265.dylib").write_bytes(b"")
        (lib_dir / "libaom.a").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "arm64", "libde265.dylib": "x86_64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("libde265 archs 'x86_64' do not include arm64", out)

    def test_assert_vcpkg_artefacts_macos_aom_missing_static_fails(self):
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libde265.dylib").write_bytes(b"")
        (lib_dir / "libaom.dylib").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "arm64", "libde265.dylib": "arm64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("libaom.a absent", out)

    def test_assert_vcpkg_artefacts_macos_aom_dylib_present_fails(self):
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libde265.dylib").write_bytes(b"")
        (lib_dir / "libaom.a").write_bytes(b"")
        (lib_dir / "libaom.dylib").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "arm64", "libde265.dylib": "arm64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("libaom dylib(s) present", out)

    def test_assert_vcpkg_artefacts_macos_aom_wrong_arch_fails(self):
        """CORRECTED 2026-09-13 (lead8-pyci-opus ruling, parity restoration):
        this test used to assert the OPPOSITE -- that a wrong-arch aom
        .a still passed, on a false premise that the shell never checked
        aom's arch. macos_build.yml:364-367 has always run `lipo -archs`
        against libaom.a and failed on a mismatch (the shell's own comment:
        aom follows the HOST cpu on the cross leg unless AOM_TARGET_CPU is
        forced). The old test pinned a dropped check and made it look
        deliberate; this one pins the restored check instead."""
        lib_dir = self._macos_lib_dir()
        (lib_dir / "libwebp.a").write_bytes(b"")
        (lib_dir / "libde265.dylib").write_bytes(b"")
        (lib_dir / "libaom.a").write_bytes(b"")
        fake = self._lipo_fake({"libwebp.a": "arm64", "libde265.dylib": "arm64", "libaom.a": "x86_64"})
        with mock.patch.object(run_module, "run", side_effect=fake):
            rc, out, _ = _run_captured(
                provision.assert_vcpkg_artefacts, "macos", "arm64-osx-heif", str(self.tmp), "arm64"
            )
        self.assertEqual(rc, 1)
        self.assertIn("libaom.a archs 'x86_64' do not include arm64", out)

    # ---- verify_interpreter ------------------------------------------------

    # ---- ensure_cmake -------------------------------------------------

    # ---- ninja (WI-29, push 8b) ----------------------------------------

    # ---- apt (WI-29, push 8b) -------------------------------------------


if __name__ == "__main__":
    unittest.main()
