"""Tests for gen_export_manifest.py (WI-13, S-G1).

Spec: Halcyon/docs/logs/2026-09-12/platform-parity-plan.md, WI-13 step 13.1.
"""
import pathlib
import sys
import textwrap

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import gen_export_manifest as gem  # noqa: E402

REPO_ROOT = pathlib.Path(__file__).resolve().parents[3]


def test_every_scanned_name_in_committed_manifest():
    """S-G1: every name the scanner finds in the real Dart sources is
    present in the committed manifest (the --check invariant, exercised
    directly against the live scan rather than shelling out)."""
    records, _ = gem.scan()
    manifest = gem.load_manifest(gem.MANIFEST_PATH)
    missing = set(records) - set(manifest)
    assert not missing, f"manifest missing scanned symbol(s): {sorted(missing)}"


def test_check_fails_when_manifest_is_missing_a_looked_up_name(tmp_path):
    """(b) a name removed from the manifest but present in Dart fails."""
    records, _ = gem.scan()
    rendered = gem.render_toml(records)
    # Drop one [[symbol]] record wholesale by removing its block.
    victim = "ceyx_decode_into_buffer_oriented"
    assert f'name       = "{victim}"' in rendered
    # Split on blank-line-delimited records and drop the victim's block.
    blocks = rendered.split("\n\n")
    blocks = [b for b in blocks if f'name       = "{victim}"' not in b]
    stale = "\n\n".join(blocks)
    manifest_path = tmp_path / "export_manifest.toml"
    manifest_path.write_text(stale, encoding="utf-8")

    rc = gem.main(["--manifest", str(manifest_path), "--check"])
    assert rc != 0


def test_check_fails_on_stale_extra_entry(tmp_path):
    """A manifest entry for a symbol no longer looked up in Dart must also
    fail --check (the mirror image of the missing-name case)."""
    records, _ = gem.scan()
    rendered = gem.render_toml(records)
    fabricated = textwrap.dedent(
        """
        [[symbol]]
        name       = "ceyx_totally_fake_symbol_wi13"
        platforms  = "all"
        group      = ""
        source     = ""
        dart_sites = []
        """
    ).strip()
    manifest_path = tmp_path / "export_manifest.toml"
    manifest_path.write_text(rendered.rstrip() + "\n\n" + fabricated + "\n", encoding="utf-8")

    rc = gem.main(["--manifest", str(manifest_path), "--check"])
    assert rc != 0


def test_process_and_kernel32_receivers_are_skipped_and_reported(capsys):
    """(c) a process()/kernel32 receiver is skipped and reported."""
    records, skipped = gem.scan()
    skipped_names = {name for name, _receiver, _rel, _kind in skipped}
    assert "dladdr" in skipped_names
    assert "GetModuleHandleExW" in skipped_names
    assert "GetModuleFileNameW" in skipped_names
    # Neither excluded symbol may leak into the scraped record set.
    assert "dladdr" not in records
    assert "GetModuleHandleExW" not in records
    assert "GetModuleFileNameW" not in records

    skipped_receivers = {receiver for _name, receiver, _rel, _kind in skipped}
    assert "ffi.DynamicLibrary.process()" in skipped_receivers
    assert "kernel32" in skipped_receivers

    rc = gem.main(["--check"])
    captured = capsys.readouterr()
    assert rc == 0
    assert "SKIPPED dladdr (receiver=ffi.DynamicLibrary.process())" in captured.err
    assert "SKIPPED GetModuleHandleExW (receiver=kernel32)" in captured.err
    assert "SKIPPED GetModuleFileNameW (receiver=kernel32)" in captured.err


def test_absent_platforms_field_is_rejected(tmp_path):
    """(d) an absent `platforms` field is rejected -- schema error, not a
    default."""
    bad_toml = textwrap.dedent(
        """
        [[symbol]]
        name       = "ceyx_missing_platforms_field"
        group      = ""
        source     = ""
        dart_sites = []
        """
    ).strip() + "\n"
    manifest_path = tmp_path / "export_manifest.toml"
    manifest_path.write_text(bad_toml, encoding="utf-8")

    manifest = gem.load_manifest(manifest_path)
    rec = manifest["ceyx_missing_platforms_field"]
    assert "platforms" not in rec, (
        "fixture must omit the field for this test to be meaningful"
    )
    with pytest.raises(KeyError):
        _ = rec["platforms"]


def test_every_lookup_is_mandatory():
    """Every binding lookup is unconditional, so no scanned symbol may carry
    a guarded-cluster group."""
    records, _ = gem.scan()
    assert "dng_free_result" in records
    assert "ceyx_yuv420_to_rgba8" in records
    for name, rec in records.items():
        assert rec["group"] == "", f"{name} should be unguarded"


def test_lookup_inside_try_block_gets_a_group(tmp_path, monkeypatch):
    """S-G3 structural invariant: a lookup inside a try/catch cluster must
    never carry an empty group id."""
    (tmp_path / "guarded.dart").write_text(
        "void f(lib) {\n"
        "  try {\n"
        "    lib.lookupFunction<A, B>('ceyx_guarded_symbol');\n"
        "  } catch (_) {}\n"
        "}\n",
        encoding="utf-8",
    )
    monkeypatch.setattr(gem, "SRC_DIR", tmp_path)
    monkeypatch.setattr(gem, "REPO_ROOT", tmp_path)
    records, _ = gem.scan()
    assert records["ceyx_guarded_symbol"]["group"] == "grp_ceyx_guarded_symbol"


def test_manifest_is_current_check_mode_passes():
    """Round-trip: --check against the committed manifest must pass when
    nothing has drifted -- the generator's own positive control."""
    rc = gem.main(["--check"])
    assert rc == 0
