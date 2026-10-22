#!/usr/bin/env python3
"""Scan ceyx/plugin/lib/src/*.dart for native symbol lookup call sites and
write/validate native/deps/export_manifest.toml (WI-13, S-G1).

Spec: Halcyon/docs/logs/2026-09-12/platform-parity-plan.md, WI-13 step 13.1.

What this scrapes: every `<receiver>.lookupFunction<...>('name')` and
`<receiver>.lookup<...>('name')` call site across the binding files, where
`name` is a string literal (a dynamically-looked-up symbol carried in a
variable is never a manifest candidate -- there is nothing to record).

Scope exclusion (load-bearing): only lookups against the ceyx decoder handle
are scraped. The receiver expression is resolved TEXTUALLY -- this is a
scanner, not a Dart parser -- and only `_lib` (DngNativeBindings' own field)
or `lib` (the `fromLibrary`/constructor parameter every sibling binding class
uses) qualify. Two real non-ceyx receivers exist today and MUST be excluded:
`ffi.DynamicLibrary.process()` (the `dladdr` diagnostics lookup,
dng_bindings.dart) and `kernel32` (the `GetModuleHandleExW`/
`GetModuleFileNameW` diagnostics lookups added by WI-11). Every excluded
call site is reported on stderr as `SKIPPED <symbol> (receiver=<expr>)` --
visible, never silent.

Every lookup is mandatory (the bindings never guard a lookup), so every
scanned symbol must be exported on every leg.

Usage:
    gen_export_manifest.py               # regenerate and overwrite
    gen_export_manifest.py --check        # verify manifest matches scan + Dart;
                                           # non-zero exit names any mismatch
"""
import argparse
import pathlib
import re
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC_DIR = REPO_ROOT / "plugin" / "lib" / "src"
NATIVE_SRC_DIR = REPO_ROOT / "native" / "src"
MANIFEST_PATH = REPO_ROOT / "native" / "deps" / "export_manifest.toml"

ALLOWED_RECEIVERS = {"_lib", "lib"}

# Receiver: a dotted identifier, optionally call-suffixed (`.process()`),
# immediately preceding `.lookupFunction<...>(` / `.lookup<...>(`. `\s`
# already matches newlines, which is required: every multi-line call in
# this codebase wraps the receiver and the call onto separate lines.
# The generic argument list is restricted to characters that cannot appear
# outside a type signature (no `;`, `{`, `}`) -- without this restriction a
# failed match (e.g. `lib.lookup<ffi.Void>(symbol)`, whose arg is a variable,
# not a string literal) backtracks the lazy `.*?` across statement
# boundaries into an unrelated, later call site and misattributes its
# receiver/name. `(?!\w)` after the kind alternative stops "lookupFunction"
# degrading to a same-position "lookup" partial match.
CALL_RE = re.compile(
    r"(?P<receiver>[A-Za-z_][A-Za-z0-9_.]*(?:\(\))?)\s*\.\s*"
    r"(?P<kind>lookupFunction|lookup)(?!\w)\s*<[^;{}]*?>\s*\(\s*'(?P<name>[A-Za-z0-9_]+)'",
    re.DOTALL,
)



def _dart_files():
    return sorted(SRC_DIR.glob("*.dart"))


def _find_source(symbol):
    """Best-effort: the native/src file that DEFINES `symbol`, so the
    manifest's `source` field is more than a guess. Returns "" (and the
    caller records UNRESOLVED) when nothing matches -- never a wrong path."""
    if not NATIVE_SRC_DIR.is_dir():
        return ""
    pattern = re.compile(r"\b" + re.escape(symbol) + r"\s*\(")
    for path in sorted(NATIVE_SRC_DIR.rglob("*.cpp")) + sorted(
        NATIVE_SRC_DIR.rglob("*.h")
    ):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if pattern.search(text):
            return path.relative_to(REPO_ROOT).as_posix()
    return ""


def scan():
    """Returns (records, skipped) where records is a dict name -> record
    dict, and skipped is a list of (symbol, receiver, file, kind) tuples for
    every excluded-receiver call site (dladdr, kernel32)."""
    records = {}
    skipped = []

    for path in _dart_files():
        text = path.read_text(encoding="utf-8")
        rel = path.relative_to(REPO_ROOT).as_posix()

        for call in CALL_RE.finditer(text):
            receiver = call.group("receiver")
            name = call.group("name")
            if receiver not in ALLOWED_RECEIVERS:
                skipped.append((name, receiver, rel, call.group("kind")))
                continue
            rec = records.get(name)
            if rec is None:
                rec = {
                    "name": name,
                    "platforms": "all",
                    "source": _find_source(name),
                    "dart_sites": [],
                }
                records[name] = rec
            if rel not in rec["dart_sites"]:
                rec["dart_sites"].append(rel)

    return records, skipped


def _toml_escape(value):
    return value.replace("\\", "\\\\").replace('"', '\\"')


def render_toml(records):
    lines = [
        "# export_manifest.toml -- GENERATED FILE, do not hand-edit.",
        "#",
        "# Derived from the Dart lookupFunction/lookup call sites in",
        "# plugin/lib/src/*.dart by native/scripts/gen_export_manifest.py",
        "# (WI-13, platform-parity-plan.md step 13.1). Regenerate with:",
        "#   python3 native/scripts/gen_export_manifest.py",
        "# native/scripts/tests/test_gen_export_manifest.py's --check test",
        "# asserts this file is up to date with the Dart source, so it",
        "# cannot drift from what the bindings actually look up.",
        "#",
        '# `platforms = "all"` is written explicitly on every record -- an',
        "# absent field is a schema error, not a default (the",
        "# four-places-drift lesson applies to schemas too).",
        "#",
        "# Every symbol is a mandatory lookup: assert_exports.py fails a leg",
        "# whose library is missing any of them.",
        "",
    ]
    for name in sorted(records):
        rec = records[name]
        lines.append("[[symbol]]")
        lines.append(f'name       = "{_toml_escape(rec["name"])}"')
        lines.append(f'platforms  = "{_toml_escape(rec["platforms"])}"')
        lines.append(f'source     = "{_toml_escape(rec["source"])}"')
        sites = ", ".join(f'"{_toml_escape(s)}"' for s in rec["dart_sites"])
        lines.append(f"dart_sites = [{sites}]")
        lines.append("")
    return "\n".join(lines).rstrip() + "\n"


def load_manifest(path):
    import tomllib

    with open(path, "rb") as fh:
        data = tomllib.load(fh)
    return {rec["name"]: rec for rec in data.get("symbol", [])}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", default=None, help="override manifest path")
    parser.add_argument(
        "--check",
        action="store_true",
        help="verify the committed manifest matches the Dart source; do not write",
    )
    args = parser.parse_args(argv)

    manifest_path = pathlib.Path(args.manifest) if args.manifest else MANIFEST_PATH

    records, skipped = scan()
    for name, receiver, rel, kind in skipped:
        print(
            f"SKIPPED {name} (receiver={receiver}) [{kind}] in {rel}",
            file=sys.stderr,
        )

    rendered = render_toml(records)

    if args.check:
        if not manifest_path.exists():
            print(
                f"::error::{manifest_path} does not exist; run without --check to generate it.",
                file=sys.stderr,
            )
            return 1
        existing = load_manifest(manifest_path)
        scanned_names = set(records)
        existing_names = set(existing)
        missing = scanned_names - existing_names
        extra = existing_names - scanned_names
        if missing:
            for name in sorted(missing):
                sites = ", ".join(records[name]["dart_sites"])
                print(
                    f"::error::manifest missing '{name}', looked up in Dart at {sites}",
                    file=sys.stderr,
                )
        if extra:
            for name in sorted(extra):
                print(
                    f"::error::manifest has stale entry '{name}' -- no longer looked up in Dart",
                    file=sys.stderr,
                )
        if missing or extra:
            return 1
        current_text = manifest_path.read_text(encoding="utf-8")
        if current_text != rendered:
            print(
                "::error::export_manifest.toml is stale (regenerated content differs); "
                "run `python3 native/scripts/gen_export_manifest.py` and commit the result.",
                file=sys.stderr,
            )
            return 1
        print("export_manifest.toml is up to date.")
        return 0

    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    manifest_path.write_text(rendered, encoding="utf-8")
    print(f"Wrote {manifest_path} ({len(records)} symbols).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
