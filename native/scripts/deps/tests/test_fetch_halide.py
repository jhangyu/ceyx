"""Tests for fetch_halide.py -- all runnable on macOS/Linux without network.

Mirrors test_win_jxl_dist.py's TestTranscriptionMatchesTheShellScript
pattern: every pin transcribed from the former Halide fetch shell script is checked
mechanically against that file's source text, not eyeballed.
"""
from __future__ import annotations

import sys
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import fetch_halide  # noqa: E402


class TestFrozenTranscriptionMatchesTheDeletedShellScript(unittest.TestCase):
    """The former Halide fetch shell script was DELETED in the same commit set as this
    freeze (round 3, task #8 / 2026-09-01 contract item 11 / ENTRY-POINT
    RULE): windows_build.yml's last remaining call site was rewired to
    ``build_deps.py fetch halide`` (linux_build.yml, macos_build.yml and
    android_build.yml already called the Python replacement), so the .sh
    had zero remaining consumers. Same pattern as
    test_win_jxl_dist.py's ``TestFrozenTranscriptionMatchesTheDeletedShellScript``
    and test_fetch_libjxl.py's ``TestFrozenPinsMatchTheDeletedShellScript``.

    These values are FROZEN LITERALS, copied (not retyped) from the last
    revision of the former Halide fetch shell script at commit
    7d786775a9797fee98e441b7ab1721a0a04c0ad7 (``git show
    7d786775a9797fee98e441b7ab1721a0a04c0ad7:native/scripts/fetch_halide_v21_dist.sh``
    recovers the full original text). A value changing here without a
    corresponding intentional edit to fetch_halide.py is exactly as much a
    red flag as a live-diff mismatch against the .sh would have been.
    """

    def test_commit_matches(self) -> None:
        self.assertEqual(fetch_halide.HALIDE_COMMIT, "b629c80de18f1534ec71fddd8b567aa7027a0876")

    def test_version_matches(self) -> None:
        self.assertEqual(fetch_halide.HALIDE_VERSION, "21.0.0")

    def test_platform_tags_match(self) -> None:
        self.assertEqual(
            fetch_halide._PLATFORM_TABLE,
            {
                ("Darwin", "arm64"): ("arm-64-osx", "tar.gz"),
                ("Darwin", "x86_64"): ("x86-64-osx", "tar.gz"),
                ("Linux", "arm64"): ("arm-64-linux", "tar.gz"),
                ("Linux", "x86_64"): ("x86-64-linux", "tar.gz"),
                ("Windows", "x86_64"): ("x86-64-windows", "zip"),
                ("Windows", "x86_32"): ("x86-32-windows", "zip"),
            },
        )


class TestAlreadyPresent(unittest.TestCase):
    def test_false_when_empty(self) -> None:
        with TemporaryDirectory() as tmp:
            self.assertFalse(fetch_halide.already_present(Path(tmp)))

    def test_true_with_posix_archive(self) -> None:
        with TemporaryDirectory() as tmp:
            dest = Path(tmp)
            (dest / "lib").mkdir()
            (dest / "lib" / "libHalide.a").write_bytes(b"x")
            self.assertTrue(fetch_halide.already_present(dest))

    def test_true_with_windows_import_lib(self) -> None:
        with TemporaryDirectory() as tmp:
            dest = Path(tmp)
            (dest / "lib").mkdir()
            (dest / "lib" / "Halide.lib").write_bytes(b"x")
            self.assertTrue(fetch_halide.already_present(dest))

    def test_true_with_upstream_windows_zip_layout(self) -> None:
        with TemporaryDirectory() as tmp:
            dest = Path(tmp)
            (dest / "lib" / "Release").mkdir(parents=True)
            (dest / "lib" / "Release" / "Halide.lib").write_bytes(b"x")
            self.assertTrue(fetch_halide.already_present(dest))


if __name__ == "__main__":
    unittest.main()
