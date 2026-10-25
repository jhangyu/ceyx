#!/usr/bin/env python3
"""Colour identity: parallel decoding must not change decoded colour (user
decree 2026-09-05).

Drives test_concurrent_decode at threads=1 (serial) and threads=5
(concurrent5) over a fixed DNG corpus and compares the sha256 of every
decode_<i>.raw dump between the two runs. The criterion is bit-identity,
never PSNR. Absolute pixels are pinned elsewhere (the decode matrix SHA gate),
so no recorded baseline is read here.

Usage:
  run_colour_identity.py --binary <test_concurrent_decode> --workdir <dir> [--corpus <file>...]

Output per input:
  colour|file=<name>|serial=<hex>|concurrent5=<hex>|match=<YES|NO>
Final line:
  colour|verdict=<IDENTICAL|DIFFERENT>
Exit 0 iff every file matches and every dump is non-degenerate, else 1.
"""
import argparse
import hashlib
import math
import os
import shutil
import subprocess
import sys

from check_time import timed

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CORPUS_DEFAULT = ["image_samples/lossless_dng_sample.dng", "image_samples/bayer_conc_a.dng",
                  "image_samples/bayer_conc_b.dng", "image_samples/lossy_dng_sample.dng"]


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def decode(binary, out_dir, threads, files, repeat):
    """Runs one test_concurrent_decode process; returns {index: (sha256, dump path, width, height)}
    for decode_<i>.raw, i = argument position (not completion order), or None on failure."""
    os.makedirs(out_dir, exist_ok=True)
    cmd = [binary, out_dir, str(threads), *(["--repeat", str(repeat)] if repeat > 1 else []), *files]
    with timed("ColourIdentity", f"decode threads={threads}"):
        proc = subprocess.run(cmd, capture_output=True, text=True,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    print(f"[{threads} thread(s)] rc={proc.returncode} cmd={' '.join(cmd)}")
    if proc.returncode != 0:
        print(proc.stdout[-2000:] + proc.stderr[-2000:])
        return None
    dumps = {}
    for i in range(len(files)):
        raw = os.path.join(out_dir, f"decode_{i}.raw")
        dims = os.path.join(out_dir, f"decode_{i}.dims")
        if not os.path.exists(raw) or not os.path.exists(dims):
            print(f"FAIL: expected dump missing: {raw}")
            return None
        with open(dims) as fh:
            width, height = (int(v) for v in fh.read().split())
        dumps[i] = (sha256_file(raw), raw, width, height)
    return dumps


def non_degenerate(path, width, height):
    """A zero-filled or wrongly sized dump hashes stably while meaning nothing."""
    size = os.path.getsize(path)
    if size != width * height * 3:
        return False, f"size={size} expected={width * height * 3}"
    with open(path, "rb") as fh:
        distinct = len(set(fh.read(min(size, 1 << 20))))
    return distinct >= 8, f"distinct_byte_values={distinct}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--workdir", required=True, help="scratch directory for the dumps (removed at the end)")
    ap.add_argument("--corpus", nargs="+", default=CORPUS_DEFAULT, help="repo-relative files")
    args = ap.parse_args()
    files = [os.path.join(ROOT, f) for f in args.corpus]
    missing = [f for f in files if not os.path.isfile(f)] + ([] if os.path.isfile(args.binary) else [args.binary])
    if missing:
        print(f"colour|verdict=DIFFERENT (missing input {missing})")
        return 1
    serial = decode(args.binary, os.path.join(args.workdir, "serial"), 1, files, 1)
    # Pad with --repeat so at least 5 slots are in flight.
    concurrent = decode(args.binary, os.path.join(args.workdir, "concurrent5"), 5, files,
                        max(1, math.ceil(5 / len(files))))
    ok = serial is not None and concurrent is not None
    for i, f in enumerate(files if ok else []):
        s_sha, s_path, width, height = serial[i]
        c_sha = concurrent[i][0]
        sane, detail = non_degenerate(s_path, width, height)
        match = s_sha == c_sha
        ok = ok and match and sane
        print(f"colour|file={os.path.basename(f)}|serial={s_sha}|concurrent5={c_sha}|match={'YES' if match else 'NO'}"
              f"|{'ok' if sane else 'DEGENERATE'} {detail}")
    shutil.rmtree(args.workdir, ignore_errors=True)
    print(f"colour|verdict={'IDENTICAL' if ok else 'DIFFERENT'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
