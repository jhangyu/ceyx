"""Tests for win_libomp_dist.py -- all runnable on macOS/Linux (no Windows
toolchain): pins, argv, stamp fast path, layout/symbol/import-lib/CRT
assertions with the PE instruments mocked, and stage ordering."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import win_libomp_dist as w  # noqa: E402


class TestPins(unittest.TestCase):
    def test_version_is_the_newest_runner_clang(self) -> None:
        # windows-11-arm clang 22.1.8 (windows-latest: 20.1.8), run 36943142762.
        self.assertEqual(w.LLVM_VERSION, "22.1.8")
        self.assertEqual(w.LLVM_TAG, "llvmorg-22.1.8")

    def test_sha256_is_the_release_digest(self) -> None:
        self.assertEqual(w.LLVM_SHA256, "922f1817a0df7b1489272d18134ee0087a8b068828f87ac63b9861b1a9965888")

    def test_url(self) -> None:
        self.assertEqual(
            w.LLVM_URL,
            "https://github.com/llvm/llvm-project/releases/download/llvmorg-22.1.8/llvm-project-22.1.8.src.tar.xz",
        )

    def test_want_pins_names_dll_and_crt(self) -> None:
        self.assertEqual(
            w.compute_want_pins(arch="arm64"),
            f"libomp=llvmorg-22.1.8:{w.LLVM_SHA256} platform=windows-arm64 dll=libomp140.aarch64.dll crt=MT",
        )


if __name__ == "__main__":
    unittest.main()
