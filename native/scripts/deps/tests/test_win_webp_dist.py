"""Tests for win_webp_dist.py -- all runnable on macOS/Linux (spec §8.1).

Round 3: the carrier was proven green on a real Windows CI leg (run
https://github.com/jhangyu/ceyx/actions/runs/33422633434, head
522e913b4b6178f1c128bf3b48058e88603ad36c, self-captured
``WEBP_DIST_WINDOWS_RC=0``) and the produced dist was byte-compared against
the committed native/third_party/libwebp-dist-windows tree (headers,
pkgconfig, cmake, licence and PROVENANCE.md are digest-identical; the five
``.lib`` binaries differ -- non-reproducible compiler output across build
runs, not a logic regression -- see docs/logs for the full finding).
the former Windows libwebp shell script was then deleted; its transcription test
is frozen below to literals, same pattern as test_win_jxl_dist.py's
``TestFrozenTranscriptionMatchesTheDeletedShellScript``.
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import win_webp_dist  # noqa: E402


class TestFrozenTranscriptionMatchesTheDeletedShellScript(unittest.TestCase):
    """The former Windows libwebp shell script was DELETED in this commit set (round 3
    task #12 closeout) once the carrier-built dist was proven green on a
    real Windows CI leg (run 33422633434, head
    522e913b4b6178f1c128bf3b48058e88603ad36c).

    These values are FROZEN LITERALS, copied (not retyped) from the last
    revision of the former Windows libwebp shell script at commit
    d125df8e830b9c7e98541b34fff42ab694abde2b (``git show
    d125df8e830b9c7e98541b34fff42ab694abde2b:native/scripts/build_libwebp_dist_windows.sh``
    recovers the full original text). A value changing here without a
    corresponding intentional edit to ``win_webp_dist.py`` is exactly as
    much a red flag as a live-diff mismatch against the .sh would have been.
    """

    def test_version_matches(self) -> None:
        self.assertEqual(win_webp_dist.WEBP_VERSION, "1.6.0")

    def test_sha256_matches(self) -> None:
        self.assertEqual(
            win_webp_dist.WEBP_SHA256,
            "e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564",
        )

    def test_url_pattern_matches(self) -> None:
        self.assertEqual(
            win_webp_dist.WEBP_URL,
            "https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-1.6.0.tar.gz",
        )

    def test_required_libs_match(self) -> None:
        self.assertEqual(
            win_webp_dist.REQUIRED_LIBS,
            ("libwebp.lib", "libwebpmux.lib", "libwebpdemux.lib", "libsharpyuv.lib"),
        )

    def test_required_headers_match(self) -> None:
        self.assertEqual(
            win_webp_dist.REQUIRED_HEADERS,
            ("include/webp/encode.h", "include/webp/decode.h", "include/webp/mux.h"),
        )

    def test_encoder_symbols_match(self) -> None:
        self.assertEqual(
            win_webp_dist.REQUIRED_ENCODER_SYMBOLS,
            ("WebPEncodeRGBA", "WebPEncodeLosslessRGBA"),
        )

    def test_mux_symbols_match(self) -> None:
        self.assertEqual(win_webp_dist.REQUIRED_MUX_SYMBOLS, ("WebPMuxSetChunk", "WebPMuxAssemble"))

    def test_cmake_flags_match(self) -> None:
        self.assertEqual(
            win_webp_dist._CMAKE_ARGS_BASE,
            (
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_C_COMPILER=clang-cl",
                "-DCMAKE_CXX_COMPILER=clang-cl",
                "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
                "-DBUILD_SHARED_LIBS=OFF",
                "-DWEBP_BUILD_ANIM_UTILS=OFF",
                "-DWEBP_BUILD_CWEBP=OFF",
                "-DWEBP_BUILD_DWEBP=OFF",
                "-DWEBP_BUILD_GIF2WEBP=OFF",
                "-DWEBP_BUILD_IMG2WEBP=OFF",
                "-DWEBP_BUILD_VWEBP=OFF",
                "-DWEBP_BUILD_WEBPINFO=OFF",
                "-DWEBP_BUILD_WEBPMUX=OFF",
                "-DWEBP_BUILD_EXTRAS=OFF",
            ),
        )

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
