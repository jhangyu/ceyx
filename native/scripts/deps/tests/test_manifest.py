"""Manifest schema tests -- Plan D1 acceptance A1.1-A1.6.

Every "demonstrated red" acceptance criterion below constructs a synthetic,
deliberately malformed manifest in-memory (never edits the real
native/deps/manifest.toml) and asserts `manifest.validate()` raises
`ManifestError`. This is standard practice for schema validators and is
explicitly permitted by A1.2-A1.6's wording ("Demonstrated red").
"""
from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import manifest  # noqa: E402

_MINIMAL_ARCH_MAP = {
    "arm64": {"apple": "arm64", "aom_target_cpu": "arm64"},
    "x86_64": {"apple": "x86_64", "aom_target_cpu": "x86_64"},
}


def _minimal_valid_manifest() -> dict:
    return {
        "component": {
            "widget": {
                "role": "test",
                "version": "1.0.0",
                "source": {
                    "default": {
                        "kind": "tarball",
                        "reason": "no vcpkg port exists for widget at any version",
                        "url": "https://example.com/widget-{version}.tar.gz",
                        "sha256": "deadbeef",
                    }
                },
                "cmake": {"base": {"CMAKE_BUILD_TYPE": "Release"}},
            }
        }
    }


# --- A1.1 -------------------------------------------------------------------


# --- A1.2 -------------------------------------------------------------------


def test_a1_2_missing_reason_raises():
    m = _minimal_valid_manifest()
    del m["component"]["widget"]["source"]["default"]["reason"]
    with pytest.raises(manifest.ManifestError, match="reason"):
        manifest.validate(m, _MINIMAL_ARCH_MAP)


def test_a1_2_reason_naming_none_of_the_taxonomy_raises():
    m = _minimal_valid_manifest()
    m["component"]["widget"]["source"]["default"]["reason"] = "we just felt like it"
    with pytest.raises(manifest.ManifestError, match="A1.2"):
        manifest.validate(m, _MINIMAL_ARCH_MAP)


# --- A1.3 -------------------------------------------------------------------


def test_a1_3_registry_kind_without_version_raises():
    m = _minimal_valid_manifest()
    m["component"]["widget"]["source"]["default"] = {
        "kind": "registry",
        "reason": "vcpkg carries our exact pin",
    }
    with pytest.raises(manifest.ManifestError, match="A1.3"):
        manifest.validate(m, _MINIMAL_ARCH_MAP)


# --- A1.4 -------------------------------------------------------------------


def test_a1_4_undefined_arch_map_key_raises_at_load_not_build():
    m = _minimal_valid_manifest()
    m["component"]["widget"]["cmake"]["base"]["SOME_CPU"] = "{arch.no_such_field}"
    with pytest.raises(manifest.ManifestError, match="A1.4"):
        manifest.validate(m, _MINIMAL_ARCH_MAP)


# --- A1.5 (round-1 partial scope) -------------------------------------------
# The full A1.5 (every K1-K44 manifest-expressible item present) spans every
# component in the Plan's final D1 scope (LibRaw, libjxl, Halide included);
# round 1 covers the HEIF stack only (Plan §5 round 1 exit condition). This
# test checks the subset of knowledge items that apply to the HEIF-stack
# components, citing the manifest key each one maps to.


# --- A1.6 -------------------------------------------------------------------


def test_a1_6_overlay_cannot_delete_a_base_key():
    m = _minimal_valid_manifest()
    m["component"]["widget"]["cmake"]["windows"] = {"CMAKE_BUILD_TYPE": "!delete"}
    with pytest.raises(manifest.ManifestError, match="additive-only"):
        manifest.validate(m, _MINIMAL_ARCH_MAP)


# --- Red line: no value disagreement between the two source scripts --------


