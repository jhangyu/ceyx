#!/usr/bin/env python3
r"""Build-time guard: every GPU-shared (Workgroup) producer is >= 32 bits wide.

WHY: a Halide Func materialised at a GPU block loop level becomes an array in
the Workgroup storage class, and the Adreno 750 Vulkan driver miscompiles that
array when its element type is narrower than 32 bits -- silently (kernel rc 0,
wrong pixels; uint8 gave 24,000,000/24,000,000 wrong G/B, uint32 gave 0). The
rule is written at RawBayerDemosaicGenerator.cpp ("every staged producer must
be at least 32 bits wide"); a written rule does not stop new code, so this
script enforces it on every AOT kernel the build generates.

INSTRUMENT: the lowered Halide statement (`-e stmt`, emitted next to every AOT
archive by cmake/halide_aot.cmake), never the generator source. The quantity is
the shared-memory argument of each GPU dispatch:

  halide_metal_run (metal[0],  "_kernel_...", t1, t2, 1, 16, 16, 1, 0 + (1024*4), ...)
  halide_vulkan_run(vulkan[0], "_kernel_...", t1, t2, 1, 16, 16, 1, 0 + (1024*4), ...)
                                              \_ grid _/  \_ block _/  \_ shared _/

`(N*W)` is <element count> * <element width in bytes>; W < 4 fails. This form
is textually identical on Metal and Vulkan (the Vulkan kernel itself is SPIR-V,
not greppable), so one check covers both backends.

FAILS (exit 1) on: a narrow staged producer; a shared-memory expression it does
not recognise (a human must read it, never a silent pass); an archive whose
.stmt is missing (a generator command that stopped emitting it); no GPU
dispatch in any statement (the instrument would be looking at nothing).

Usage: check_gpu_producer_width.py --stamp <file> <archive.stmt> [...]
The stamp file is written only on success (the build's up-to-date marker).
"""

import argparse
import re
import sys
from pathlib import Path

DISPATCH_RE = re.compile(r"halide_(?P<backend>metal|vulkan)_run\s*\(")
# The shared-memory argument, anchored on the six grid/block arguments that
# precede it so a stray "N*W" elsewhere in the call cannot be mistaken for it.
SHARED_RE = re.compile(
    r",\s*(?:\d+|[A-Za-z_][\w.]*)"  # blocks x
    r",\s*(?:\d+|[A-Za-z_][\w.]*)"  # blocks y
    r",\s*\d+"                      # blocks z
    r",\s*\d+,\s*\d+,\s*\d+"        # threads x, y, z
    r",\s*(?P<shared>[^,]+?)\s*,")  # shared memory bytes
SHARED_STAGED_RE = re.compile(
    r"^\s*\d+\s*\+\s*\(\s*(?P<elements>\w+)\s*\*\s*(?P<width>\d+)\s*\)\s*$")
SHARED_ZERO_RE = re.compile(r"^\s*0\s*$")

MINIMUM_WIDTH_BYTES = 4  # 32 bits: the measured threshold


def check_statement(path, failures):
    """Returns the number of GPU dispatches in one lowered statement."""
    text = path.read_text(encoding="utf-8", errors="replace")
    dispatches = 0
    for match in DISPATCH_RE.finditer(text):
        dispatches += 1
        line_end = text.find("\n", match.start())
        call = text[match.start():line_end if line_end != -1 else len(text)]
        where = "%s dispatch %d (%s)" % (path.name, dispatches, match.group("backend"))
        shared_match = SHARED_RE.search(call)
        if shared_match is None:
            failures.append("%s: shared-memory argument not found" % where)
            continue
        shared = shared_match.group("shared")
        if SHARED_ZERO_RE.match(shared):
            continue
        staged = SHARED_STAGED_RE.match(shared)
        if staged is None:
            failures.append("%s: unrecognised shared-memory expression %r -- a human "
                            "must read this" % (where, shared))
            continue
        width = int(staged.group("width"))
        print("[GpuProducerWidth] %s: staged producer elements=%s width_bytes=%d" %
              (where, staged.group("elements"), width))
        if width < MINIMUM_WIDTH_BYTES:
            failures.append(
                "%s: staged producer element width %d bytes, expected >= %d. A "
                "sub-32-bit Workgroup array is miscompiled by the Adreno Vulkan "
                "driver without any error (RawBayerDemosaicGenerator.cpp rule 2)."
                % (where, width, MINIMUM_WIDTH_BYTES))
    return dispatches


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stamp", required=True, type=Path)
    parser.add_argument("statements", nargs="+", type=Path)
    arguments = parser.parse_args()
    arguments.stamp.unlink(missing_ok=True)  # a failed run must not stay "up to date"

    failures = []
    total_dispatches = 0
    for statement in arguments.statements:
        if not statement.is_file():
            failures.append("%s: missing; every AOT generator command must emit stmt "
                            "(cmake/halide_aot.cmake DNG_AOT_EMIT)" % statement)
            continue
        total_dispatches += check_statement(statement, failures)
    if total_dispatches == 0 and not failures:
        failures.append("no GPU dispatch in %d statement(s); the check sees nothing"
                        % len(arguments.statements))

    for failure in failures:
        print("[GpuProducerWidth] FAIL: %s" % failure)
    print("[GpuProducerWidth] statements=%d dispatches=%d failures=%d -> %s" %
          (len(arguments.statements), total_dispatches, len(failures),
           "FAIL" if failures else "PASS"))
    if failures:
        return 1
    arguments.stamp.write_text("pass\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
