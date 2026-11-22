"""Tests for fetch_halide.py -- all runnable on macOS/Linux without network."""
from __future__ import annotations

import sys
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import fetch_halide  # noqa: E402


def _make_dist(dest: Path, version: str) -> None:
    (dest / "lib" / "cmake" / "Halide").mkdir(parents=True)
    (dest / "lib" / "cmake" / "Halide" / "HalideConfig.cmake").write_text("", encoding="utf-8")
    (dest / "VERSION").write_text(f"halide/Halide@v{version}\nasset: x\n", encoding="utf-8")


class TestAlreadyPresent(unittest.TestCase):
    def test_false_when_empty(self) -> None:
        with TemporaryDirectory() as tmp:
            self.assertFalse(fetch_halide.already_present(Path(tmp)))

    def test_true_with_pinned_version(self) -> None:
        with TemporaryDirectory() as tmp:
            _make_dist(Path(tmp), fetch_halide.HALIDE_VERSION)
            self.assertTrue(fetch_halide.already_present(Path(tmp)))

    def test_false_with_older_version(self) -> None:
        with TemporaryDirectory() as tmp:
            _make_dist(Path(tmp), "21.0.0")
            self.assertFalse(fetch_halide.already_present(Path(tmp)))


if __name__ == "__main__":
    unittest.main()
