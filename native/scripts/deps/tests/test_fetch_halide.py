"""Tests for fetch_halide.py -- all runnable on macOS/Linux without network."""
from __future__ import annotations

import sys
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import fetch_halide  # noqa: E402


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
