"""A-T2: android dist acquisition, ELF assertion helpers, and the libwebp
expectation table.

None of these tests need an NDK or a built dist: the NDK is faked as a
directory layout (the tools are never executed on the paths under test), and
the ELF/symbol assertions read captured dump FILES, which is exactly the
capture-then-grep shape the real checks use.
"""
from __future__ import annotations

import sys
from pathlib import Path

import pytest

_SCRIPTS = Path(__file__).resolve().parents[2]  # native/scripts
if str(_SCRIPTS) not in sys.path:
    sys.path.insert(0, str(_SCRIPTS))

from deps import android_dist  # noqa: E402
from deps import manifest as manifest_mod  # noqa: E402


def _load():
    return manifest_mod.load()


# ---------------------------------------------------------------------------
# acquisition


# ---------------------------------------------------------------------------
# ELF helpers (capture then grep)


# ---------------------------------------------------------------------------
# expectation table / dist shape


def test_vendor_licences_refuses_to_ship_a_dist_with_no_licence(tmp_path: Path) -> None:
    loaded = _load()
    stage = tmp_path / "stage" / "libwebp-1.6.0"
    stage.mkdir(parents=True)
    (stage / "README.md").write_text("no licence here", encoding="utf-8")
    with pytest.raises(android_dist.AndroidDistError):
        android_dist.vendor_licences(loaded, "libwebp", tmp_path / "dist", tmp_path / "stage")
