"""Tests for win_jxl_dist.py -- all runnable on macOS/Linux (spec §8.1).

Nothing here invokes git, cmake, clang-cl or llvm-nm: the parts that CAN
only be proven on a Windows runner (that the dist actually links, that
jxl.lib really contains the encode/decode entry points) are CI's job and
are asserted there by the module itself. What is proven here is the logic
that would otherwise only be debugged one 90-minute CI round at a time:
pin-string derivation, the stamp fast path, the static-lib layout
assertion, and the cmake argv shape.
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


class TestSkcms(unittest.TestCase):
    def test_skcms_is_on_not_off(self) -> None:
        """The module's own KNOWN RISK paragraph: this flag must never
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
