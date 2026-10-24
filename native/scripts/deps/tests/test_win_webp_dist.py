"""Tests for win_webp_dist.py -- all runnable on macOS/Linux (spec §8.1)."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import win_webp_dist  # noqa: E402


class TestRuntime(unittest.TestCase):
    def test_multithreaded_runtime_not_dynamic(self) -> None:
        self.assertIn("-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded", win_webp_dist._CMAKE_ARGS_BASE)


class TestVendorLicense(unittest.TestCase):
    def test_copies_license(self) -> None:
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "src"
            dist = root / "dist"
            src.mkdir()
            (src / "COPYING").write_text("bsd", encoding="utf-8")
            win_webp_dist.vendor_license(src, dist)
            self.assertEqual((dist / "share" / "licenses" / "libwebp" / "COPYING").read_text(encoding="utf-8"), "bsd")

    def test_red_when_missing(self) -> None:
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "src"
            src.mkdir()
            with self.assertRaises(win_webp_dist.WindowsWebpError):
                win_webp_dist.vendor_license(src, root / "dist")


if __name__ == "__main__":
    unittest.main()


class TestCpuCmakeNeonFix(unittest.TestCase):
    """libwebp 1.6.0 cmake/cpu.cmake attaches -mfpu=neon under clang-cl even
    for flag-free NEON (aarch64); patch_cpu_cmake skips it, and refuses to
    apply when the anchor is not present exactly once."""

    _ORIG = (
        "  else()\n"
        "    if(MSVC AND SIMD_ENABLE_FLAGS)\n"
        "      list(GET SIMD_ENABLE_FLAGS ${I_SIMD} SIMD_COMPILE_FLAG)\n"
    )

    def test_patches_the_single_anchor(self) -> None:
        with TemporaryDirectory() as tmp:
            (Path(tmp) / "cmake").mkdir()
            (Path(tmp) / "cmake" / "cpu.cmake").write_text(self._ORIG)
            win_webp_dist.patch_cpu_cmake(Path(tmp))
            text = (Path(tmp) / "cmake" / "cpu.cmake").read_text()
        self.assertIn('if(MSVC AND SIMD_ENABLE_FLAGS AND NOT WEBP_SIMD_FLAG STREQUAL "NEON")', text)

    def test_missing_anchor_fails_loudly(self) -> None:
        with TemporaryDirectory() as tmp:
            (Path(tmp) / "cmake").mkdir()
            (Path(tmp) / "cmake" / "cpu.cmake").write_text("# upstream moved the line\n")
            with self.assertRaises(win_webp_dist.WindowsWebpError):
                win_webp_dist.patch_cpu_cmake(Path(tmp))
