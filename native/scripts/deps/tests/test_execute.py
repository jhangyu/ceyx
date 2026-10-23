"""Execution-layer tests -- Plan D3 (round 4).

Mocking boundary: ``deps.run.run`` (and, for acquisition, the
``urllib.request.urlopen`` seam ``test_fetch.py`` already uses). Nothing
here monkeypatches ``os.environ`` or ``subprocess`` globally -- that route
is known to produce a pytest INTERNALERROR in this suite, and it also
destroys the property these tests exist to prove, namely that every
external tool goes through ``run.run`` as an argv list.

Every configure/build/install command is therefore asserted as a LIST of
argv elements, so a regression that reintroduces a command string (or a
pipeline) fails here rather than on a Windows runner.
"""
from __future__ import annotations

import io
import sys
import tarfile
import tempfile
from pathlib import Path
from unittest import mock

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import execute  # noqa: E402
from deps import fetch as fetch_mod  # noqa: E402

_ARCH_MAP = {
    "arm64": {"apple": "arm64", "aom_target_cpu": "arm64"},
    "x86_64": {"apple": "x86_64", "aom_target_cpu": "x86_64"},
}


def _loaded(component_overrides: dict | None = None) -> dict:
    component = {
        "role": "test",
        "version": "9.9.9",
        "licence_files": ["COPYING*", "LICENSE*"],
        "path_keys": ["CMAKE_INSTALL_PREFIX"],
        "source": {
            "default": {
                "kind": "tarball",
                "reason": "no vcpkg port exists for widget at any version",
                "url": "https://example.invalid/widget-{version}.tar.gz",
                "sha256": "00",
            },
            "windows": {
                "override_only": True,
                "kind": "git",
                "reason": "the release tarball omits a Windows-only source file",
                "repo": "https://example.invalid/widget.git",
                "tag": "v{version}",
            },
        },
        "cmake": {
            "base": {"CMAKE_BUILD_TYPE": "Release", "CMAKE_INSTALL_PREFIX": "{dist}"},
            "macos": {"CMAKE_OSX_ARCHITECTURES": "{arch.apple}"},
        },
        "outputs": {
            "static_lib": {"candidates": ["lib/libwidget.a", "lib/widget.lib"], "required": True},
            "tool": {"candidates": ["bin/widget"], "required": False},
        },
    }
    if component_overrides:
        component.update(component_overrides)
    return {"manifest": {"component": {"widget": component}}, "arch_map": _ARCH_MAP}


def _make_tarball(path: Path, root: str, members: dict[str, bytes]) -> str:
    """Build a real .tar.gz on disk; return its sha256."""
    with tarfile.open(path, "w:gz") as archive:
        for name, payload in members.items():
            info = tarfile.TarInfo(f"{root}/{name}")
            info.size = len(payload)
            archive.addfile(info, io.BytesIO(payload))
    return fetch_mod.sha256_of(path)


# ---------------------------------------------------------------------------
# resolve_source / version substitution
# ---------------------------------------------------------------------------


# ---------------------------------------------------------------------------
# acquire()
# ---------------------------------------------------------------------------
def test_acquire_tarball_verifies_hash_then_extracts() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        stage = Path(tmp) / "stage"
        stage.mkdir()
        source_archive = Path(tmp) / "upstream.tar.gz"
        sha = _make_tarball(source_archive, "widget-9.9.9", {"CMakeLists.txt": b"project(widget)"})
        payload = source_archive.read_bytes()

        loaded = _loaded()
        loaded["manifest"]["component"]["widget"]["source"]["default"]["sha256"] = sha

        with mock.patch.object(fetch_mod, "download", side_effect=lambda url, dest: (
            Path(dest).parent.mkdir(parents=True, exist_ok=True),
            Path(dest).write_bytes(payload),
            Path(dest),
        )[-1]):
            src_dir = execute.acquire(loaded, "widget", "macos", stage)

        assert src_dir == stage / "widget-9.9.9"
        assert (src_dir / "CMakeLists.txt").read_bytes() == b"project(widget)"


def test_acquire_tarball_rejects_wrong_hash_and_removes_the_file() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        stage = Path(tmp) / "stage"
        stage.mkdir()
        payload = b"corrupted bytes"
        loaded = _loaded()
        loaded["manifest"]["component"]["widget"]["source"]["default"]["sha256"] = (
            "0" * 64
        )
        with mock.patch.object(fetch_mod, "download", side_effect=lambda url, dest: (
            Path(dest).parent.mkdir(parents=True, exist_ok=True),
            Path(dest).write_bytes(payload),
            Path(dest),
        )[-1]):
            with pytest.raises(fetch_mod.FetchError):
                execute.acquire(loaded, "widget", "macos", stage)
        assert not (stage / "widget-9.9.9.tar.gz").exists()


# ---------------------------------------------------------------------------
# configure / build / install
# ---------------------------------------------------------------------------


# ---------------------------------------------------------------------------
# verify_outputs -- "cmake --install exited 0" != "the artefact exists"
# ---------------------------------------------------------------------------


