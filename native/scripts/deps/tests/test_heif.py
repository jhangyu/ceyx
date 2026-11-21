"""Unix HEIF assembly tests -- Plan D3 round 4, the port of
The former Unix HEIF shell script.

The point of this file is that EVERY assertion the shell script made is
demonstrated RED here, against the real manifest where the data comes from
it. A ported check that silently never fires would be indistinguishable
from a working one on a green CI run -- which is exactly the class of
defect the original script's comments spend most of their length warning
about.

Mocking boundary: ``deps.heif.run`` and ``deps.execute.run`` only. No
global monkeypatching of ``os.environ`` or ``subprocess`` (forbidden route:
it produces a pytest INTERNALERROR in this suite); the one environment
variable this module reads, ``CEYX_VCPKG_PREFIX``, is set through pytest's
own ``monkeypatch.setenv`` fixture, which is scoped and undone per test.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path
from unittest import mock

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import heif  # noqa: E402
from deps import manifest as manifest_mod  # noqa: E402

REAL = manifest_mod.load()


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
def _fake_runner(outputs: dict[str, str]):
    """Return a run() stand-in that maps argv[0] to canned stdout and records
    every call. Always returns an argv LIST in the CompletedProcess so a
    caller that stringified its command would be visible here."""
    calls: list[list[str]] = []

    def _run(argv, **kwargs):
        calls.append(list(argv))
        return subprocess.CompletedProcess(list(argv), 0, outputs.get(argv[0], ""), "")

    _run.calls = calls  # type: ignore[attr-defined]
    return _run


_GOOD_SYMBOLS = (
    "0000000000001000 T _heif_decode_image\n"
    "0000000000002000 T _heif_context_get_encoder_for_format\n"
    "0000000000003000 T _kvz_api_get\n"
    "0000000000004000 T _aom_codec_av1_cx\n"
    "0000000000005000 T _aom_codec_av1_dx\n"
)
_GOOD_DEPS = "\t@rpath/libde265.0.dylib (compatibility version 1.0.0)\n"


# ---------------------------------------------------------------------------
# Stamp: byte-compatible with the shell script's WANT_PINS
# ---------------------------------------------------------------------------







# ---------------------------------------------------------------------------
# Capability assertions -- each demonstrated RED
# ---------------------------------------------------------------------------



def test_x265_symbols_are_red_gpl_contamination() -> None:
    with pytest.raises(heif.HeifError) as exc:
        heif.check_symbols(_GOOD_SYMBOLS + "0000 T _x265_encoder_open\n", _GOOD_DEPS)
    assert "GPL-2.0" in str(exc.value)







# ---------------------------------------------------------------------------
# Arch assertions
# ---------------------------------------------------------------------------





# ---------------------------------------------------------------------------
# vcpkg copy-out: libde265
# ---------------------------------------------------------------------------
def _seed_vcpkg_prefix(tmp_path: Path, *, de265_name: str = "libde265.0.dylib") -> Path:
    prefix = tmp_path / "vcpkg-installed" / "arm64-osx-heif"
    (prefix / "lib").mkdir(parents=True)
    (prefix / "include" / "libde265").mkdir(parents=True)
    (prefix / "include" / "aom").mkdir(parents=True)
    (prefix / "share" / "aom").mkdir(parents=True)
    (prefix / "lib" / de265_name).write_bytes(b"MACHO")
    (prefix / "lib" / "libaom.a").write_bytes(b"!<arch>")
    (prefix / "include" / "libde265" / "de265.h").write_text("/* de265 */")
    (prefix / "include" / "aom" / "aom_encoder.h").write_text("/* enc */")
    (prefix / "include" / "aom" / "aom_decoder.h").write_text("/* dec */")
    (prefix / "share" / "aom" / "copyright").write_text("BSD-2 + PATENTS")
    return prefix








# ---------------------------------------------------------------------------
# vcpkg copy-out: aom
# ---------------------------------------------------------------------------




# ---------------------------------------------------------------------------
# Licence vendoring
# ---------------------------------------------------------------------------


def test_aom_licence_is_red_when_the_vcpkg_copyright_is_absent(tmp_path, monkeypatch) -> None:
    """PATENTS matters specifically (K6): the Alliance for Open Media Patent
    License 1.0 is a SEPARATE grant on top of BSD-2."""
    prefix = _seed_vcpkg_prefix(tmp_path)
    (prefix / "share" / "aom" / "copyright").unlink()
    monkeypatch.setenv("CEYX_VCPKG_PREFIX", str(prefix))
    with pytest.raises(heif.HeifError) as exc:
        heif.vendor_licences(REAL, tmp_path / "dist", tmp_path / "stage")
    assert "attribution duty" in str(exc.value)


def test_licence_vendoring_is_red_when_a_source_tree_has_no_licence_file(tmp_path, monkeypatch) -> None:
    prefix = _seed_vcpkg_prefix(tmp_path)
    monkeypatch.setenv("CEYX_VCPKG_PREFIX", str(prefix))
    stage = tmp_path / "stage"
    # Present but empty of licence files -> must fail rather than ship
    # an empty share/licenses/<name>/ directory.
    (stage / f"libheif-{heif._component(REAL, 'libheif')['version']}").mkdir(parents=True)
    with pytest.raises(heif.HeifError) as exc:
        heif.vendor_licences(REAL, tmp_path / "dist", stage)
    assert "no licence file found for libheif" in str(exc.value)



# ---------------------------------------------------------------------------
# Driver
# ---------------------------------------------------------------------------







# ---------------------------------------------------------------------------
# The manifest really is the single source of the build options (the whole
# point of the port): assert the rendered argv reproduces the flags the shell
# script passed by hand.
# ---------------------------------------------------------------------------



# ---------------------------------------------------------------------------
# A-T4: android (NDK cross-compile) leg.
#
# Every test below is a mechanical encoding of a failure this leg can produce
# SILENTLY -- a stamp that cannot see a missing component, a capability lost
# to a non-fatal cmake probe, a versioned SONAME that only fails on a device.
# ---------------------------------------------------------------------------
def _fake_ndk(tmp_path: Path) -> Path:
    """A directory shaped enough like an NDK for tool/revision resolution."""
    ndk = tmp_path / "ndk"
    binaries = ndk / "toolchains" / "llvm" / "prebuilt" / "darwin-x86_64" / "bin"
    binaries.mkdir(parents=True)
    for tool in ("llvm-nm", "llvm-readelf", "llvm-strip"):
        (binaries / tool).write_text("#!/bin/sh\n", encoding="utf-8")
    (ndk / "source.properties").write_text(
        "Pkg.Desc = Android NDK\nPkg.Revision = 27.2.12479018\n", encoding="utf-8"
    )
    return ndk








def test_android_x265_absence_is_checked_against_the_full_table_too() -> None:
    # The forbidden check must see EVERY table: a GPL symbol hiding in the one
    # we did not read is exactly the contamination it exists to catch.
    dynamic = (
        "0000000000001000 T heif_decode_image\n"
        "0000000000002000 T heif_context_get_encoder_for_format\n"
    )
    full = (
        dynamic
        + "0000000000003000 t kvz_api_get\n"
        + "0000000000004000 t aom_codec_av1_cx\n"
        + "0000000000005000 t aom_codec_av1_dx\n"
        + "0000000000006000 t x265_encoder_open\n"
    )
    with pytest.raises(heif.HeifError) as exc:
        heif.check_symbols(dynamic, "0x1 (NEEDED) [libde265.so]", full_symbols=full)
    assert "GPL" in str(exc.value)





def test_android_alignment_below_16kb_is_red(tmp_path: Path) -> None:
    """CI run 33460559016 shipped both libraries with p_align 0x1000, which is
    what turned this from a measurement into an assertion (plan F5 order:
    measure first, then gate on the measured value). A 4 KB-aligned library
    does not load on a 16 KB-page device, and nothing in this project executes
    on one -- so this check is the only thing standing between that defect and
    a user."""
    ndk = str(_fake_ndk(tmp_path))
    library = tmp_path / "libheif.so"
    library.write_bytes(b"")
    four_kb = (
        "  Type   Offset   VirtAddr   PhysAddr   FileSiz  MemSiz   Flg Align\n"
        "  LOAD   0x000000 0x00000000 0x00000000 0x001000 0x001000 R   0x1000\n"
    )
    with mock.patch.object(heif, "run", _fake_runner({heif.ndk_tool(ndk, "llvm-readelf"): four_kb})):
        with pytest.raises(heif.HeifError) as exc:
            heif.measure_android_alignment(tmp_path, [library], ndk)
    assert "max-page-size=16384" in str(exc.value)
    # The measurement must survive the failure: a run that goes red still has
    # to leave the numbers behind to read.
    assert (tmp_path / "share" / "provenance" / "android_so_alignment.txt").is_file()









