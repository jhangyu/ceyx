#!/usr/bin/env python3
"""Concurrent-decode throughput gate: two decode lanes against one, per route.

Not part of the test suite (run_tests.py never calls it); run it by hand:

  python3 native/scripts/throughput_gate.py --adb-serial <serial>   # phone (Vulkan)
  python3 native/scripts/throughput_gate.py --local                 # this host

Phone prerequisite (Android build of the driver):
  python3 native/scripts/build_native_watchdog.py --platform android \\
      --target test_concurrent_decode_android --cmake-arg=-DDNG_ENABLE_HEIF=OFF \\
      --cmake-arg=-DCEYX_ENABLE_JXL=OFF

Judging rules (fixed before any number was taken):
  1. one test_concurrent_decode process per route: one untimed prime decode,
     then ROUNDS_DISCARDED + ROUNDS_TIMED rounds; a round is one burst at
     width 1 and one at width 2 (no output dumps), alternating which goes
     first, so slow drift (thermal) hits both widths alike; discarded rounds
     absorb first-use lane growth;
  2. one sample = one burst; throughput = burst decodes / the driver's own
     burst wall time; a timed sample over SAMPLE_LIMIT_MS fails the route;
  3. ratio = median(width 2) / median(width 1) over the timed rounds;
     required ratio from the device's capability line: discrete memory 1.3,
     Vulkan unified memory 1.2, Metal unified memory none;
  3b. every width's median >= MIN_BASELINE_RATIO x this device's recorded
     median (throughput_baseline.json, keyed by api|device|memory model); a
     device with no recorded baseline exits 77 (never a pass); --record
     writes the baseline only from a run in which every route passes;
  4. the verdict is refused (exit 1) when a width's robust spread
     (1.4826 x median absolute deviation / median) exceeds MAX_SPREAD: the
     device was not quiet; the plain cv is printed too. Robust, because the
     verdict uses medians: a lone outlier burst (two lanes colliding on the
     GPU) moves the cv past 5% (gate_record.out, RAW width 2: cv 6.4%) but
     not the median;
  5. a failed decode, a non-zero driver exit or a missing BURST line fails;
  6. one verdict per invocation; never re-run until it passes.
"""
import argparse
import json
import os
import re
import shlex
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "native" / "tests"))
import run_decode_matrix  # noqa: E402  (NDK lookup shared with the phone runner)

ROUNDS_DISCARDED = 1
ROUNDS_TIMED = 8
MAX_SPREAD = 0.05
SAMPLE_LIMIT_MS = 1000  # user ruling 2026-10-24: every single check finishes within 1 s
SKIP_RC = 77
# Bursts are sized so every sample stays under 1 s on the Mali phone (each decode <= 500 ms):
# - the four DNG files in one width-1 burst took 1007 ms (gate_run2.out), so the DNG corpus is
#   two routes of two files each;
# - wide_repeat sets the width-2 burst; RAW runs 3 decodes per lane, because with 2 per lane
#   the start/drain alignment of the two lanes made the samples bimodal (cv 5.0%, gate_run1.out).
ROUTES = {
    "dng-large": {"repeat": 1, "wide_repeat": 2,
                  "files": ["image_samples/lossless_dng_sample.dng", "image_samples/lossy_dng_sample.dng"]},
    "dng-small": {"repeat": 1, "wide_repeat": 2,
                  "files": ["image_samples/bayer_conc_a.dng", "image_samples/bayer_conc_b.dng"]},
    "raw": {"repeat": 4, "wide_repeat": 6, "files": ["image_samples/raw_sample.arw"]},
}
REMOTE_ROOT = "/data/local/tmp/ceyx-throughput"
ANDROID_BUILD = "native/build-android/android-arm64"
# Not anchored: the driver's stdout and stderr share one stream and may join mid-line.
BURST_RE = re.compile(r"BURST index=(\d+) threads=(\d+) decodes=(\d+) wall_ms=([0-9.]+)")
CAPABILITY_RE = re.compile(r"gpu\|ev=capability\|api=(\w+)\|device=([^|]*)\|.*?\|unified_memory=(\d)\|")
BASELINE_PATH = ROOT / "native/scripts/throughput_baseline.json"
MIN_BASELINE_RATIO = 0.95  # contract: concurrent throughput no worse than 0.95 x the recorded baseline
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


class Local:
    """Runs the host build of the driver."""

    def __init__(self, build_dir):
        self.binary = ROOT / build_dir / "test_concurrent_decode"
        self.out_dir = ROOT / "native/scripts/tmp/throughput_gate"
        if not self.binary.is_file():
            sys.exit(f"GATE throughput FAIL: missing {self.binary}")
        self.out_dir.mkdir(parents=True, exist_ok=True)

    def run(self, options, files):
        argv = [str(self.binary), str(self.out_dir), *options, *(str(ROOT / f) for f in files)]
        proc = subprocess.run(argv, capture_output=True, text=True, creationflags=NO_WINDOW)
        return proc.returncode, proc.stdout + proc.stderr


class Phone:
    """Runs the Android build of the driver over adb; the device directory persists, pushes are incremental."""

    def __init__(self, serial, build_dir, ndk):
        self.adb = ["adb", "-s", serial]
        build = ROOT / build_dir
        ndk = ndk or run_decode_matrix._select_ndk_candidate(run_decode_matrix._candidate_ndk_roots())
        libcxx = run_decode_matrix._libcxx_path(Path(ndk), "arm64-v8a") if ndk else None
        if libcxx is None:
            sys.exit(f"GATE throughput FAIL: no libc++_shared.so (NDK {ndk or 'not found'}; pass --android-ndk)")
        files = [build / "test_concurrent_decode_android", build / "libdng_decoder_native.so", libcxx]
        missing = [str(f) for f in files if not f.is_file()]
        if missing:
            sys.exit(f"GATE throughput FAIL: missing {missing} (build command in this script's docstring)")
        self.lib = f"{REMOTE_ROOT}/lib"
        self.shell(f"mkdir -p {self.lib} {REMOTE_ROOT}/image_samples {REMOTE_ROOT}/out")
        for local in files:
            self.push(local, f"{self.lib}/{local.name}")
        for route in ROUTES.values():
            for sample in route["files"]:
                self.push(ROOT / sample, f"{REMOTE_ROOT}/{sample}")
        self.shell(f"chmod 755 {self.lib}/test_concurrent_decode_android")

    def shell(self, command):
        proc = subprocess.run([*self.adb, "shell", command], capture_output=True, text=True, creationflags=NO_WINDOW)
        if proc.returncode != 0:
            sys.exit(f"GATE throughput FAIL: adb shell rc={proc.returncode}: {command}\n{proc.stdout}{proc.stderr}")

    def push(self, local, remote):
        proc = subprocess.run([*self.adb, "push", "--sync", str(local), remote], capture_output=True, text=True,
                              creationflags=NO_WINDOW)
        if proc.returncode != 0:
            sys.exit(f"GATE throughput FAIL: adb push {local}: {proc.stdout}{proc.stderr}")

    def run(self, options, files):
        argv = [f"{self.lib}/test_concurrent_decode_android", f"{REMOTE_ROOT}/out",
                *options, *(f"{REMOTE_ROOT}/{f}" for f in files)]
        command = (f"cd {REMOTE_ROOT} ; export LD_LIBRARY_PATH={self.lib} ; "
                   f"export DNG_VK_PIPELINE_CACHE_PATH={REMOTE_ROOT}/vk_pipeline_cache.bin ; "
                   + " ".join(shlex.quote(a) for a in argv) + " 2>&1 ; exit $?")
        proc = subprocess.run([*self.adb, "shell", command], capture_output=True, text=True, creationflags=NO_WINDOW)
        return proc.returncode, proc.stdout + proc.stderr


def measure(runner, route, log):
    """{width: [(img/s, wall ms)]} over the timed rounds of one driver process, plus its output."""
    spec = ROUTES[route]
    rounds = ROUNDS_DISCARDED + ROUNDS_TIMED
    options = ["2", "--prime", "1", "--repeat", str(spec["repeat"]), "--no-dump", "--alternate-rounds", str(rounds),
               "--wide-repeat", str(spec["wide_repeat"])]
    rc, text = runner.run(options, spec["files"])
    log.write(f"=== {route} rc={rc}\n{text}")
    bursts = BURST_RE.findall(text)
    if rc != 0 or len(bursts) != 2 * rounds:
        sys.exit(f"GATE throughput FAIL: {route} rc={rc} burst lines {len(bursts)} of {2 * rounds}\n{text[-800:]}")
    samples = {1: [], 2: []}
    for index, width, decodes, wall_ms in bursts:
        if int(index) // 2 >= ROUNDS_DISCARDED:
            samples[int(width)].append((int(decodes) / (float(wall_ms) / 1000.0), float(wall_ms)))
    return samples, text


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    target = ap.add_mutually_exclusive_group(required=True)
    target.add_argument("--adb-serial")
    target.add_argument("--local", action="store_true")
    ap.add_argument("--build-dir", help=f"repo-relative (default native/build, or {ANDROID_BUILD} with --adb-serial)")
    ap.add_argument("--android-ndk", default=os.environ.get("ANDROID_NDK_HOME"))
    ap.add_argument("--log", default="native/scripts/tmp/throughput_gate/gate.log", help="repo-relative")
    ap.add_argument("--record", action="store_true",
                    help=f"write this device's medians to {BASELINE_PATH.relative_to(ROOT)} (refused unless every route passes)")
    args = ap.parse_args(argv)
    runner = (Phone(args.adb_serial, args.build_dir or ANDROID_BUILD, args.android_ndk) if args.adb_serial
              else Local(args.build_dir or "native/build"))
    baselines = json.loads(BASELINE_PATH.read_text()) if BASELINE_PATH.is_file() else {}
    log_path = ROOT / args.log
    log_path.parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    need = key = None
    bad = 0
    recorded = {}
    with open(log_path, "w") as log:
        for route in ROUTES:
            measured, text = measure(runner, route, log)
            if key is None:
                capability = CAPABILITY_RE.search(text)
                if capability is None:
                    sys.exit("GATE throughput FAIL: the driver printed no capability line")
                api, device, unified = capability.group(1), capability.group(2), capability.group(3) == "1"
                key = f"{api}|{device}|{'unified' if unified else 'discrete'}"
                need = 1.3 if not unified else 1.2 if api == "vulkan" else 0.0
                print(f"device {key} required width2/width1={need if need else 'none'} "
                      f"baseline={'recorded' if key in baselines else 'none'}", flush=True)
            samples = {w: [rate for rate, _ in s] for w, s in measured.items()}
            slowest_ms = max(wall for s in measured.values() for _, wall in s)
            medians = {w: statistics.median(s) for w, s in samples.items()}
            cvs = {w: statistics.pstdev(s) / medians[w] for w, s in samples.items()}
            ratio = medians[2] / medians[1]
            spreads = {w: 1.4826 * statistics.median(abs(x - medians[w]) for x in s) / medians[w]
                       for w, s in samples.items()}
            noisy = [w for w, spread in spreads.items() if spread > MAX_SPREAD]
            base = baselines.get(key, {}).get("routes", {}).get(route)
            below = [w for w in medians if base is not None and medians[w] < MIN_BASELINE_RATIO * base[str(w)]]
            ok = not noisy and not below and slowest_ms <= SAMPLE_LIMIT_MS and (not need or ratio >= need)
            bad += not ok
            recorded[route] = {str(w): round(m, 3) for w, m in medians.items()}
            print(f"{'ok  ' if ok else 'FAIL'} {route}: width1 median={medians[1]:.3f} img/s cv={cvs[1]:.3f} spread={spreads[1]:.3f} "
                  f"samples={[round(x, 3) for x in samples[1]]} | width2 median={medians[2]:.3f} img/s "
                  f"cv={cvs[2]:.3f} spread={spreads[2]:.3f} samples={[round(x, 3) for x in samples[2]]} | ratio={ratio:.3f} "
                  f"need>={need if need else 'none'} | slowest sample {slowest_ms:.0f} ms (limit {SAMPLE_LIMIT_MS})"
                  + (f" | baseline {base} floor x{MIN_BASELINE_RATIO}" if base else "")
                  + (f" | below the baseline floor at width {below}" if below else "")
                  + (f" | spread above {MAX_SPREAD} at width {noisy}: device not quiet" if noisy else ""), flush=True)
    seconds = time.monotonic() - started
    if args.record:
        if bad:
            print(f"RECORD REFUSED: a route failed ({seconds:.1f}s, log {args.log})")
            return 1
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True).stdout.strip()
        baselines[key] = {"commit": commit, "recorded_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                          "routes": recorded}
        BASELINE_PATH.write_text(json.dumps(baselines, indent=2, sort_keys=True) + "\n")
        print(f"RECORDED baseline for {key} ({seconds:.1f}s, log {args.log})")
        return 0
    if not bad and key not in baselines:
        print(f"GATE throughput SKIP: no recorded baseline for {key}; record one with --record "
              f"({seconds:.1f}s, log {args.log})")
        return SKIP_RC
    print(f"GATE throughput {'FAIL' if bad else 'PASS'} ({seconds:.1f}s, log {args.log})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
