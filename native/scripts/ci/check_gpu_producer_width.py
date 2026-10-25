#!/usr/bin/env python3
"""Guard: every producer staged in GPU shared memory is >= 32 bits wide.

WHY: a Halide Func materialised at a GPU block loop and then run across the
GPU threads becomes an array in the Workgroup storage class. The Adreno 750
Vulkan driver miscompiles such an array when its element type is narrower
than 32 bits (uint8: 24,000,000 of 24,000,000 wrong G/B pixels, silent, kernel
RC 0; uint32: zero). See native/generators/RawBayerDemosaicGenerator.cpp rule 2.

WHAT IT READS: generator source only (native/generators/*.cpp, *.h), so it is
a static check allowed in compile-only CI. The list of producers is DERIVED,
not hand-kept:
  * a staged producer is any `X.compute_at(...)` statement whose chain also
    calls `.gpu_threads(` (block-level compute_at run across the thread loop);
  * `Func a = b.X;` aliases resolve to the last name;
  * every definition `X(...) = <rhs>;` of that name in the same file is read,
    and each value (the elements of a `Tuple(...)`, else the whole rhs) must
    start with `cast<T>(` where T is a 32-bit-or-wider type.
A producer whose definition is missing or whose type cannot be read this way
FAILS: an unrecognised form must be read by a human, never silently passed.

KNOWN LIMITS: proves declared width of the definition only (not a later
narrowing inside the expression), and does not see a producer staged in a
file outside native/generators/. Thread-loop-level compute_at (no
.gpu_threads in the chain) is per-thread registers, not shared, and is skipped.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
GENERATORS_DIR = REPO_ROOT / "native" / "generators"
MIN_WIDTH_BITS = 32  # the measured threshold, not a preference

COMPUTE_AT_RE = re.compile(r"\b(?P<name>\w+)\s*\.\s*compute_at\s*\(")
ALIAS_RE = re.compile(r"\bFunc\s+(?P<alias>\w+)\s*=\s*(?:[\w.]*\.)?(?P<real>\w+)\s*;")
CAST_RE = re.compile(r"^(?:Halide::)?cast<\s*(?P<type>[\w:]+)\s*>\s*\(")
TYPE_BITS_RE = re.compile(r"^(?:std::)?u?int(?P<bits>\d+)_t$")
TYPE_FLOAT_BITS = {"float": 32, "double": 64}


def strip_comments(text: str) -> str:
    """Blank comments, keeping every newline so line numbers stay true."""
    def blank(match):
        return re.sub(r"[^\n]", " ", match.group(0))
    return re.sub(r"//[^\n]*|/\*.*?\*/", blank, text, flags=re.DOTALL)


def line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def statement_end(text: str, start: int) -> int:
    """Offset of the `;` ending the statement that begins at `start`."""
    depth = 0
    for index in range(start, len(text)):
        char = text[index]
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
        elif char == ";" and depth <= 0:
            return index
    return len(text)


def split_top_level(text: str) -> list[str]:
    parts, depth, current = [], 0, []
    for char in text:
        if char in "([{<":
            depth += 1
        elif char in ")]}>":
            depth -= 1
        if char == "," and depth == 0:
            parts.append("".join(current))
            current = []
        else:
            current.append(char)
    parts.append("".join(current))
    return parts


def type_bits(name: str):
    if name in TYPE_FLOAT_BITS:
        return TYPE_FLOAT_BITS[name]
    match = TYPE_BITS_RE.match(name)
    return int(match.group("bits")) if match else None


def value_problem(value: str):
    """None when `value` starts with a >=32-bit cast, else the reason."""
    match = CAST_RE.match(value.strip())
    if not match:
        return "value %r does not start with a readable cast<T>(" % value.strip()[:40]
    bits = type_bits(match.group("type"))
    if bits is None:
        return "unrecognised element type %s" % match.group("type")
    if bits < MIN_WIDTH_BITS:
        return "element type %s is %d bits, below %d" % (
            match.group("type"), bits, MIN_WIDTH_BITS)
    return None


def staged_producers(text: str):
    """Yield (name, line) for each shared-staged producer in comment-free text."""
    aliases = {m.group("alias"): m.group("real") for m in ALIAS_RE.finditer(text)}
    for match in COMPUTE_AT_RE.finditer(text):
        statement = text[match.start():statement_end(text, match.start())]
        if ".gpu_threads(" not in statement:
            continue
        name = match.group("name")
        yield aliases.get(name, name), line_of(text, match.start())


def definitions(text: str, name: str):
    """Yield (line, reason or None) per definition `name(...) = rhs;` in text."""
    definition_re = re.compile(r"(?<!\w)%s\s*\([^;=]*\)\s*=(?!=)" % re.escape(name))
    for match in definition_re.finditer(text):
        rhs = text[match.end():statement_end(text, match.end())].strip()
        if rhs.startswith("Tuple("):
            values = split_top_level(rhs[len("Tuple("):rhs.rfind(")")])
        else:
            values = [rhs]
        for value in values:
            yield line_of(text, match.start()), value_problem(value)


def check_all(texts: dict):
    """Return (staged producer count, failure strings). texts: rel path -> source."""
    count, failures = 0, []
    for rel, text in texts.items():
        for name, site_line in staged_producers(text):
            count += 1
            # Same-file definitions win; an alias like `block.X` lives in a header.
            found = [(rel, d) for d in definitions(text, name)]
            if not found:
                found = [(r, d) for r, t in texts.items() for d in definitions(t, name)]
            if not found:
                failures.append("%s:%d: GPU-shared producer `%s`: no definition "
                                "`%s(...) = ...` found" % (rel, site_line, name, name))
            for def_rel, (def_line, problem) in found:
                if problem:
                    failures.append(
                        "%s:%d: GPU-shared producer `%s` (staged at %s:%d): %s "
                        "-- a sub-32-bit Workgroup array is silently miscompiled by "
                        "the Adreno Vulkan driver (RawBayerDemosaicGenerator.cpp rule 2)"
                        % (def_rel, def_line, name, rel, site_line, problem))
    return count, failures


def main() -> int:
    files = sorted(list(GENERATORS_DIR.glob("*.cpp")) + list(GENERATORS_DIR.glob("*.h")))
    texts = {str(p.relative_to(REPO_ROOT)): strip_comments(p.read_text(encoding="utf-8"))
             for p in files}
    total, failures = check_all(texts)
    print("[GpuProducerWidth] files=%d staged_producers=%d failures=%d"
          % (len(files), total, len(failures)))
    if total == 0:
        failures.append("no GPU-shared producer found in %s -- the scan cannot "
                        "answer the question (pattern drift?)" % GENERATORS_DIR)
    for failure in failures:
        print("[GpuProducerWidth] FAIL: " + failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
