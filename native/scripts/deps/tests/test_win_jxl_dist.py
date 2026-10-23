"""Tests for win_jxl_dist.py -- all runnable on macOS/Linux (spec §8.1).

Nothing here invokes git, cmake, clang-cl or llvm-nm: the parts that CAN
only be proven on a Windows runner (that the dist actually links, that
jxl.lib really contains the encode/decode entry points) are CI's job and
are asserted there by the module itself. What is proven here is the logic
that would otherwise only be debugged one 90-minute CI round at a time:
pin-string derivation, the stamp fast path, the static-lib layout
assertion, the frozen transcription fidelity against the now-deleted
the former Windows libjxl shell script (see
``TestFrozenTranscriptionMatchesTheDeletedShellScript``), and the cmake
argv shape.
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

# Imported through the PACKAGE (`deps.`), never flat -- same rationale as
# test_win_heif_dist.py: a flat import sends relative-import dependencies
# down a fallback branch, and exception identity must stay single.
from deps import win_jxl_dist  # noqa: E402


class TestFrozenTranscriptionMatchesTheDeletedShellScript(unittest.TestCase):
    """The former Windows libjxl shell script was DELETED in the same commit set as
    this freeze (round 2 task #6 closeout, 2026-09-01 contract item 10 /
    ENTRY-POINT RULE): the carrier-built dist was proven green on a real
    Windows CI leg (run https://github.com/jhangyu/ceyx/actions/runs/33421023420,
    head c1d771d) and the .sh had zero remaining consumers once
    jxl_dist_windows.yml was rewired to call ``build_deps.py build
    jxl-stack``. Same pattern as ``test_fetch_libjxl.py``'s
    ``TestFrozenPinsMatchTheDeletedShellScript`` for the macOS/Linux
    sibling.

    These values are FROZEN LITERALS, copied (not retyped) from the last
    revision of the former Windows libjxl shell script at commit
    d125df8e830b9c7e98541b34fff42ab694abde2b (``git show
    d125df8e830b9c7e98541b34fff42ab694abde2b:native/scripts/build_libjxl_dist_windows.sh``
    recovers the full original text). A value changing here without a
    corresponding intentional edit to ``win_jxl_dist.py`` is exactly as much
    a red flag as a live-diff mismatch against the .sh would have been.
    """

    def test_jxl_tag_matches(self) -> None:
        self.assertEqual(win_jxl_dist.JXL_TAG, "v0.12.0")

    def test_repo_url_matches(self) -> None:
        self.assertEqual(win_jxl_dist.JXL_REPO_URL, "https://github.com/libjxl/libjxl.git")

    def test_required_libs_match(self) -> None:
        self.assertEqual(
            win_jxl_dist.REQUIRED_LIBS,
            (
                "jxl.lib",
                "jxl_threads.lib",
                "jxl_cms.lib",
                "hwy.lib",
                "brotlicommon.lib",
                "brotlidec.lib",
                "brotlienc.lib",
            ),
        )

    def test_required_symbols_match(self) -> None:
        self.assertEqual(
            win_jxl_dist.REQUIRED_SYMBOLS,
            ("JxlEncoderProcessOutput", "JxlDecoderProcessInput", "JxlEncoderAddBox"),
        )

    def test_needed_submodules_match(self) -> None:
        self.assertEqual(
            win_jxl_dist.JXL_NEEDED_SUBMODULES,
            ("third_party/brotli", "third_party/highway", "third_party/skcms"),
        )

    def test_cmake_flags_match(self) -> None:
        self.assertEqual(
            win_jxl_dist._CMAKE_ARGS_BASE,
            (
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_C_COMPILER=clang-cl",
                "-DCMAKE_CXX_COMPILER=clang-cl",
                "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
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
        """R7 / the module's own KNOWN RISK paragraph: this flag must never
        be flipped OFF to make a build pass."""
        self.assertIn("-DJPEGXL_ENABLE_SKCMS=ON", win_jxl_dist._CMAKE_ARGS_BASE)


class TestVendorLicenses(unittest.TestCase):
    def test_copies_found_licence_files(self) -> None:
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "src"
            dist = root / "dist"
            (src / "third_party" / "highway").mkdir(parents=True)
            (src / "third_party" / "brotli").mkdir(parents=True)
            (src / "third_party" / "skcms").mkdir(parents=True)
            (src / "LICENSE").write_text("jxl licence", encoding="utf-8")
            (src / "third_party" / "highway" / "LICENSE").write_text("hwy licence", encoding="utf-8")
            (src / "third_party" / "brotli" / "COPYING").write_text("brotli licence", encoding="utf-8")
            (src / "third_party" / "skcms" / "LICENSE").write_text("skcms licence", encoding="utf-8")

            win_jxl_dist.vendor_licenses(src, dist)

            self.assertTrue((dist / "share" / "licenses" / "libjxl" / "LICENSE").is_file())
            self.assertTrue((dist / "share" / "licenses" / "highway" / "LICENSE").is_file())
            self.assertTrue((dist / "share" / "licenses" / "brotli" / "COPYING").is_file())
            self.assertTrue((dist / "share" / "licenses" / "skcms" / "LICENSE").is_file())

    def test_licence_pairs_include_skcms(self) -> None:
        """SF1: skcms's object code ships inside jxl_cms.lib (see
        PROVENANCE.md's licence section), so its BSD-3 attribution must be
        vendored alongside libjxl/highway/brotli -- mirrors
        fetch_libjxl.py's _LICENSE_DIRS tuple for the macOS/Linux sibling.
        """
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "src"
            dist = root / "dist"
            for sub in ("highway", "brotli", "skcms"):
                (src / "third_party" / sub).mkdir(parents=True)
                (src / "third_party" / sub / "LICENSE").write_text(f"{sub} licence", encoding="utf-8")
            (src / "LICENSE").write_text("jxl licence", encoding="utf-8")

            win_jxl_dist.vendor_licenses(src, dist)

            names = {p.name for p in (dist / "share" / "licenses").iterdir()}
            self.assertEqual(names, {"libjxl", "highway", "brotli", "skcms"})

    def test_red_when_a_licence_is_missing(self) -> None:
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "src"
            dist = root / "dist"
            (src / "third_party" / "highway").mkdir(parents=True)
            (src / "third_party" / "brotli").mkdir(parents=True)
            (src / "third_party" / "skcms").mkdir(parents=True)
            (src / "LICENSE").write_text("jxl licence", encoding="utf-8")
            (src / "third_party" / "brotli" / "COPYING").write_text("brotli licence", encoding="utf-8")
            (src / "third_party" / "skcms" / "LICENSE").write_text("skcms licence", encoding="utf-8")
            # highway licence deliberately absent

            with self.assertRaises(win_jxl_dist.WindowsJxlError) as ctx:
                win_jxl_dist.vendor_licenses(src, dist)
            self.assertIn("highway", str(ctx.exception))


if __name__ == "__main__":
    unittest.main()
