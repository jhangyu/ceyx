"""Tests for win_heif_dist.py -- all runnable on macOS/Linux (spec §8.1).

Nothing here invokes cmake, clang-cl or dumpbin: the parts that CAN only be
proven on a Windows runner (that the dist links, that heif.dll really exports
heif_decode_image) are CI's job and are asserted there by the module itself.
What is proven here is the logic that would otherwise only be exercised on
Windows and would therefore be debugged one 20-minute CI round at a time:
pin-string derivation, the stamp fast path, layout resolution, and the
decode-only assertion wiring.
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

# Imported through the PACKAGE (`deps.`), never flat: a flat `import
# win_heif_dist` sends its dependencies down their direct-execution fallback
# branch, where deps/render.py's own relative import has no parent package and
# raises. Going through the package also keeps exception identity single --
# `deps.win_pe.PeInspectionError` raised inside the module is the same class
# object this test catches, which a flat second copy would silently break.
from deps import manifest, win_heif_dist  # noqa: E402


class TestDecodeOnlyAssertionSet(unittest.TestCase):
    """The Windows dist is now encode+decode capable (un-parked 2026-08-31,
    spec-windows-codec-full-green.md), but its capability assertions must
    still never be shaped as an export-table grep for the ENCODER symbols
    (R1): with WITH_REDUCED_VISIBILITY=ON a perfectly correct build exports
    neither ``kvz_api_get`` nor ``aom_codec_av1_*``. The kvazaar/aom checks
    that DO exist (below, TestEncoderCapabilityAssertions) are against the
    static archives on disk and the import table, never the export table --
    this class's name is kept ("DecodeOnly...") because it still documents
    what the *export*-table assertion set may never grow to cover."""

    def test_gpl_contamination_scan_targets_x265(self) -> None:
        self.assertEqual(win_heif_dist._FORBIDDEN_HEIF_SYMBOL, "x265")


def test_vendor_licences_fails_loud_when_aom_copyright_absent(monkeypatch, tmp_path) -> None:
    vcpkg_prefix = tmp_path / "vcpkg-installed" / "x64-windows-heif"
    vcpkg_prefix.mkdir(parents=True)
    monkeypatch.setenv("CEYX_VCPKG_PREFIX", str(vcpkg_prefix))
    dist = tmp_path / "dist"
    dist.mkdir()
    with pytest.raises(win_heif_dist.WindowsHeifError) as exc:
        win_heif_dist.vendor_licences(manifest.load(), dist, tmp_path / "stage")
    assert "aom" in str(exc.value)


if __name__ == "__main__":
    unittest.main()
