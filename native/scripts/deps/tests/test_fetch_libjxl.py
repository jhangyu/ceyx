"""Tests for fetch_libjxl.py -- all runnable on macOS/Linux without network
or a real libjxl checkout, mirroring test_win_jxl_dist.py's
TestTranscriptionMatchesTheShellScript pattern.
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import fetch_libjxl, win_jxl_dist  # noqa: E402


class TestSharesPinsWithWindowsCarrier(unittest.TestCase):
    """The whole point of importing rather than re-declaring: these must be
    object-identical, not merely equal."""

    def test_tag_is_the_same_object(self) -> None:
        self.assertIs(fetch_libjxl.JXL_TAG, win_jxl_dist.JXL_TAG)

    def test_repo_url_is_the_same_object(self) -> None:
        self.assertIs(fetch_libjxl.JXL_REPO_URL, win_jxl_dist.JXL_REPO_URL)

    def test_submodules_is_the_same_object(self) -> None:
        self.assertIs(fetch_libjxl.JXL_NEEDED_SUBMODULES, win_jxl_dist.JXL_NEEDED_SUBMODULES)


class TestFrozenPinsMatchTheDeletedShellScript(unittest.TestCase):
    """The former libjxl fetch shell script was DELETED in the same commit set as this
    module (2026-09-01 contract item 11 / ENTRY-POINT RULE): it had zero
    remaining consumers once every workflow call site was rewired to
    ``build_deps.py fetch libjxl``, and windows_build.yml never called it in
    the first place (it has no Windows branch -- see this module's
    docstring). Unlike fetch_halide.py/fetch_libraw.py (whose shell
    originals are still executed by windows_build.yml this round and so
    still exist to diff against), there is no live shell script left here
    to mechanically diff against.

    These values are therefore FROZEN LITERALS, transcribed once at
    migration time from the last revision of the former libjxl fetch shell script (git
    history has the original text if a future audit needs to re-diff). A
    value changing here without a corresponding intentional edit is exactly
    as much a red flag as a live-diff mismatch would have been.
    """

    def test_required_libs(self) -> None:
        self.assertEqual(
            fetch_libjxl.REQUIRED_LIBS,
            (
                "libjxl.a",
                "libjxl_cms.a",
                "libjxl_threads.a",
                "libhwy.a",
                "libbrotlicommon.a",
                "libbrotlidec.a",
                "libbrotlienc.a",
            ),
        )

    def test_required_symbols(self) -> None:
        self.assertEqual(
            fetch_libjxl.REQUIRED_SYMBOLS,
            ("JxlEncoderProcessOutput", "JxlDecoderProcessInput", "JxlEncoderAddBox"),
        )

    def test_cmake_flags(self) -> None:
        self.assertEqual(
            fetch_libjxl._CMAKE_ARGS_BASE,
            (
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
                "-DBUILD_SHARED_LIBS=OFF",
                "-DBUILD_TESTING=OFF",
                "-DJPEGXL_ENABLE_TOOLS=OFF",
                "-DJPEGXL_ENABLE_BENCHMARK=OFF",
                "-DJPEGXL_ENABLE_EXAMPLES=OFF",
                "-DJPEGXL_ENABLE_FUZZERS=OFF",
                "-DJPEGXL_ENABLE_DOXYGEN=OFF",
                "-DJPEGXL_ENABLE_MANPAGES=OFF",
                "-DJPEGXL_ENABLE_SJPEG=OFF",
                "-DJPEGXL_ENABLE_OPENEXR=OFF",
                "-DJPEGXL_ENABLE_SKCMS=ON",
                "-DJPEGXL_ENABLE_JNI=OFF",
                "-DJPEGXL_FORCE_SYSTEM_BROTLI=OFF",
                "-DJPEGXL_FORCE_SYSTEM_HWY=OFF",
            ),
        )

    def test_skcms_is_on_not_off(self) -> None:
        self.assertIn("-DJPEGXL_ENABLE_SKCMS=ON", fetch_libjxl._CMAKE_ARGS_BASE)

    def test_license_dirs(self) -> None:
        self.assertEqual(fetch_libjxl._LICENSE_DIRS, ("libjxl", "highway", "brotli", "skcms"))


if __name__ == "__main__":
    unittest.main()
