#!/usr/bin/env python3
"""Dart/Flutter test groups for the plugin package.

Each group is ONE aggregated entry file (plugin/test/groups/<name>_group_test.dart),
so `flutter test` compiles and boots once per group:

  dart-hermetic  tests that need no native library (DNG_NATIVE_BUILD_DIR is removed
                 from the environment so no suite can load one by accident).
  dart-dylib     tests that load the freshly built native library and the in-repo
                 samples. A missing library or sample FAILS the group; nothing skips.

CLI (exit 0 = pass, 1 = fail):
  python3 native/tests/flutter_groups.py --group dart-hermetic
  python3 native/tests/flutter_groups.py --group dart-dylib --build-dir native/build
Importable: run_group(group, repo_root, build_dir, report_path) -> int.
Output is a pass only when flutter exits 0, every test succeeded, none was skipped,
at least one test ran and exactly one suite (= one compile) was booted.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

GROUPS = {
    "dart-hermetic": "test/groups/hermetic_group_test.dart",
    "dart-dylib": "test/groups/dylib_group_test.dart",
}
ENV_BUILD_DIR = "DNG_NATIVE_BUILD_DIR"
# Project rule: no visible console window for any child process on Windows.
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def library_file_name() -> str:
    if sys.platform == "darwin":
        return "libdng_decoder_native.dylib"
    if sys.platform.startswith("win"):
        return "dng_decoder_native.dll"
    return "libdng_decoder_native.so"


def parse_dart_json(path: Path) -> dict:
    """testID -> {name, suite, result, skipped, hidden, errors} from the
    `--file-reporter json:` event stream (dart test JSON reporter protocol)."""
    suites, tests = {}, {}
    if not path.is_file():
        return tests
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        try:
            ev = json.loads(line)
        except ValueError:
            continue
        kind = ev.get("type")
        if kind == "suite":
            suites[ev["suite"]["id"]] = ev["suite"].get("path") or ""
        elif kind == "testStart":
            t = ev["test"]
            tests[t["id"]] = {"name": t.get("name", ""), "suite": suites.get(t.get("suiteID"), ""),
                              "result": None, "skipped": False, "hidden": False, "errors": []}
        elif kind == "error" and ev.get("testID") in tests:
            tests[ev["testID"]]["errors"].append(str(ev.get("error", "")))
        elif kind == "testDone" and ev.get("testID") in tests:
            tests[ev["testID"]].update(result=ev.get("result"), skipped=bool(ev.get("skipped")),
                                       hidden=bool(ev.get("hidden")))
    return tests


def _run(cmd: list, cwd: Path, env: dict) -> int:
    return subprocess.run(cmd, cwd=cwd, env=env, creationflags=_NO_WINDOW).returncode


def _capture(cmd: list) -> str:
    done = subprocess.run(cmd, capture_output=True, text=True, creationflags=_NO_WINDOW)
    return done.stdout.strip() if done.returncode == 0 else ""


def _library_identity(library: Path) -> str:
    """Mach-O UUID where dwarfdump exists, otherwise the SHA-256 of the file."""
    if shutil.which("dwarfdump"):
        uuid = _capture(["dwarfdump", "--uuid", str(library)])
        if uuid:
            return "uuid=" + " ".join(uuid.split())
    return "sha256=" + hashlib.sha256(library.read_bytes()).hexdigest()


def run_group(group: str, repo_root: Path, build_dir: Path | None, report: Path) -> int:
    plugin = repo_root / "plugin"
    entry = plugin / GROUPS[group]
    flutter = shutil.which("flutter")
    if flutter is None:
        print(f"[GROUP {group}] FAIL: flutter not found on PATH")
        return 1
    env = dict(os.environ)
    if group == "dart-hermetic":
        env.pop(ENV_BUILD_DIR, None)
        setup = ""
    else:
        if build_dir is None:
            print(f"[GROUP {group}] FAIL: --build-dir is required")
            return 1
        library = build_dir.resolve() / library_file_name()
        if not library.is_file():
            print(f"[GROUP {group}] FAIL: built library missing: {library}")
            return 1
        env[ENV_BUILD_DIR] = str(build_dir.resolve())
        setup = f"dylib={library} {_library_identity(library)} "
    version = _capture([flutter, "--version", "--machine"])
    try:
        version = json.loads(version)["frameworkVersion"]
    except (ValueError, KeyError):
        version = "unknown"
    print(f"[GROUP {group}] setup flutter={version} {setup}entry={entry}", flush=True)

    started = time.monotonic()
    rc = _run([flutter, "pub", "get"], plugin, env)
    if rc != 0:
        print(f"[GROUP {group}] FAIL: flutter pub get exited {rc}")
        return 1
    report.parent.mkdir(parents=True, exist_ok=True)
    report.unlink(missing_ok=True)
    rc = _run([flutter, "test", str(entry.relative_to(plugin)), "--file-reporter", f"json:{report}"],
              plugin, env)
    elapsed = time.monotonic() - started

    tests = {k: t for k, t in parse_dart_json(report).items() if not t["hidden"]}
    suites = {t["suite"] for t in tests.values()}
    failed = [t for t in tests.values() if t["result"] != "success"]
    skipped = [t for t in tests.values() if t["skipped"]]
    for t in failed + skipped:
        print(f"::error::{group}: {t['name']} [{t['result']}{' skipped' if t['skipped'] else ''}]")
    verdict = rc == 0 and tests and not failed and not skipped and len(suites) == 1
    print(f"[GROUP {group}] {'PASS' if verdict else 'FAIL'} flutter_rc={rc} tests={len(tests)} "
          f"failed={len(failed)} skipped={len(skipped)} suites={len(suites)} seconds={elapsed:.1f}", flush=True)
    return 0 if verdict else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument("--group", required=True, choices=sorted(GROUPS))
    parser.add_argument("--build-dir", type=Path, help="native build directory (dart-dylib only)")
    parser.add_argument("--report", type=Path, help="dart JSON report path")
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2])
    args = parser.parse_args()
    report = args.report or args.repo_root / "native" / "scripts" / "tmp" / f"flutter_group_{args.group}.json"
    return run_group(args.group, args.repo_root, args.build_dir, report)


if __name__ == "__main__":
    sys.exit(main())
