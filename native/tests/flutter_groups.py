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
  python3 native/tests/flutter_groups.py --group dart-dylib [--library-dir native/build] [--out DIR]
In-process: run_dart_hermetic(ctx) / run_dart_dylib(ctx) -> int (ctx = run_tests.GroupContext).
Output is a pass only when flutter exits 0, every test succeeded, none was skipped,
at least one test ran and exactly one suite (= one compile) was booted.
Every test's own duration (testStart to testDone) is appended to ctx.timings as
`<group>::<test name>`; run_tests.py holds each to its per-case limit.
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
from types import SimpleNamespace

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
    """testID -> {name, suite, result, skipped, hidden, errors, seconds} from the
    `--file-reporter json:` event stream (dart test JSON reporter protocol;
    `time` is milliseconds since the run started)."""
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
                              "result": None, "skipped": False, "hidden": False, "errors": [],
                              "started_ms": ev["time"], "seconds": None}
        elif kind == "error" and ev.get("testID") in tests:
            tests[ev["testID"]]["errors"].append(str(ev.get("error", "")))
        elif kind == "testDone" and ev.get("testID") in tests:
            test = tests[ev["testID"]]
            test.update(result=ev.get("result"), skipped=bool(ev.get("skipped")), hidden=bool(ev.get("hidden")),
                        seconds=(ev["time"] - test["started_ms"]) / 1000.0)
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


def run_group(group: str, ctx) -> int:
    """ctx fields: repo_root, build_dir (absolute Path), artifact_dir, env (dict),
    emit(line), judge(item, rc, text, log) -> int, inner_skips (list), timings (list)."""
    emit = ctx.emit
    plugin = ctx.repo_root / "plugin"
    entry = plugin / GROUPS[group]
    flutter = shutil.which("flutter")
    if flutter is None:
        emit(f"[GROUP {group}] FAIL: flutter not found on PATH")
        return 1
    env = dict(ctx.env)
    if group == "dart-hermetic":
        env.pop(ENV_BUILD_DIR, None)
        setup = ""
    else:
        library = ctx.build_dir / library_file_name()
        if not library.is_file():
            emit(f"[GROUP {group}] FAIL: built library missing: {library}")
            return 1
        env[ENV_BUILD_DIR] = str(ctx.build_dir)
        # The library's own dependencies (heif, libde265, ...) sit beside it. Windows
        # LoadLibrary does not search the loaded DLL's directory, so name it on PATH.
        env["PATH"] = str(ctx.build_dir) + os.pathsep + env.get("PATH", "")
        setup = f"dylib={library} {_library_identity(library)} "
    version = _capture([flutter, "--version", "--machine"])
    try:
        version = json.loads(version)["frameworkVersion"]
    except (ValueError, KeyError):
        version = "unknown"
    emit(f"[GROUP {group}] setup flutter={version} {setup}entry={entry}")

    started = time.monotonic()
    rc = _run([flutter, "pub", "get"], plugin, env)
    if rc != 0:
        emit(f"[GROUP {group}] FAIL: flutter pub get exited {rc}")
        return 1
    report = ctx.artifact_dir / f"flutter_group_{group}.json"
    report.parent.mkdir(parents=True, exist_ok=True)
    report.unlink(missing_ok=True)
    rc = _run([flutter, "test", str(entry.relative_to(plugin)), "--file-reporter", f"json:{report}"],
              plugin, env)
    elapsed = time.monotonic() - started

    tests = {k: t for k, t in parse_dart_json(report).items() if not t["hidden"]}
    for t in tests.values():
        if t["seconds"] is not None:
            ctx.timings.append((f"{group}::{t['name']}", t["seconds"]))
    suites = {t["suite"] for t in tests.values()}
    skipped = [t for t in tests.values() if t["skipped"]]
    for t in skipped:
        ctx.inner_skips.append((group, t["name"]))
        emit(f"::error::{group}: skipped test is not allowed: {t['name']}")
    failing = [t for t in tests.values() if t["result"] != "success"]
    judged_bad = 0
    for t in failing:
        text = f"{t['name']} [{t['result']}] :: " + " | ".join(" ".join(e.split()) for e in t["errors"])
        if ctx.judge(f"{group}::{t['name'][:80]}", 1, text, report) != 0:
            emit(f"::error::{group}: {t['name']} [{t['result']}] :: " + " | ".join(" ".join(e.split()) for e in t["errors"]))
            judged_bad += 1
    load_error = rc != 0 and not failing
    ok = bool(tests) and not skipped and not judged_bad and not load_error and len(suites) == 1
    emit(f"[GROUP {group}] {'PASS' if ok else 'FAIL'} flutter_rc={rc} tests={len(tests)} "
         f"failed={len(failing)} unjudged_failures={judged_bad} skipped={len(skipped)} "
         f"suites={len(suites)} seconds={elapsed:.1f}")
    return 0 if ok else 1


def run_dart_hermetic(ctx) -> int:
    return run_group("dart-hermetic", ctx)


def run_dart_dylib(ctx) -> int:
    return run_group("dart-dylib", ctx)


def main() -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument("--group", required=True, choices=sorted(GROUPS))
    parser.add_argument("--library-dir", type=Path, default=None,
                        help="native build directory (dart-dylib; default native/build)")
    parser.add_argument("--out", type=Path, help="directory for the dart JSON report")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    out = (args.out or root / "native" / "scripts" / "tmp").resolve()
    ctx = SimpleNamespace(
        repo_root=root, build_dir=(args.library_dir or root / "native" / "build").resolve(),
        artifact_dir=out, env=dict(os.environ), emit=lambda line: print(line, flush=True),
        judge=lambda item, rc, text, log: rc, inner_skips=[], timings=[])
    return run_group(args.group, ctx)


if __name__ == "__main__":
    sys.exit(main())
