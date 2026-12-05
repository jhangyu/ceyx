#!/usr/bin/env python3
"""Fail when a pure-Dart public library reaches Flutter.

Walks import/export/part directives of every library in
PURE_DART_PUBLIC_LIBRARIES through relative URIs. A reached directive is a
violation when it is a `package:` URI, `dart:ui`, or a conditional directive
(`if (` inside the directive). The failure line lists the full chain.

  python3 native/tests/check_pure_dart_libraries.py [--root DIR]

--root DIR resolves the library paths against DIR instead of the repo (used
for the red-proof copy). Exit 0 = pass, 1 = violation or missing file.
"""
import argparse
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
PURE_DART_PUBLIC_LIBRARIES = ["plugin/lib/supported_formats.dart"]

DIRECTIVE = re.compile(r"^\s*(?:import|export|part)\s[^;]*;", re.MULTILINE)
URI = re.compile(r"""['"]([^'"]+)['"]""")
CONDITIONAL = re.compile(r"\bif\s*\(")


def violations(root: Path, library: str) -> list:
    problems, seen = [], set()

    def walk(path: Path, chain: list) -> None:
        if path in seen:
            return
        seen.add(path)
        if not path.is_file():
            problems.append(f"missing file {path}: chain {' -> '.join(chain)}")
            return
        text = re.sub(r"//[^\n]*", "", path.read_text(encoding="utf-8"))
        for directive in DIRECTIVE.finditer(text):
            body = directive.group(0).strip()
            uris = URI.findall(body)
            here = chain + [f"{path.relative_to(root)}: {' '.join(body.split())}"]
            if CONDITIONAL.search(body):
                problems.append("conditional directive: " + " -> ".join(here))
            for uri in uris:
                if uri.startswith("package:") or uri == "dart:ui":
                    problems.append(f"forbidden {uri}: " + " -> ".join(here))
                elif ":" not in uri:
                    walk((path.parent / uri).resolve(), here)

    walk((root / library).resolve(), [library])
    return problems


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=REPO)
    root = parser.parse_args().root.resolve()
    failed = 0
    for library in PURE_DART_PUBLIC_LIBRARIES:
        found = violations(root, library)
        for line in found:
            print(f"[PURE DART FAIL] {line}")
        failed += len(found)
        if not found:
            print(f"[PURE DART OK] {library}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
