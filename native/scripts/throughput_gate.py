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
  1. one sample = one test_concurrent_decode process: one untimed prime
     decode, then a burst of decodes at width 1 or 2 with no output dumps;
     throughput = burst decodes / the driver's own burst wall time (process
     start, prime and teardown are outside the window);
  2. per route, ROUNDS_DISCARDED + ROUNDS_TIMED rounds; a round runs width 1
     and width 2 back to back, alternating which goes first, so slow drift
     (thermal) hits both widths alike; discarded rounds absorb cold pipelines;
  3. ratio = median(width 2) / median(width 1) over the timed rounds;
     required ratio from the device's capability line: discrete memory 1.3,
     Vulkan unified memory 1.2, Metal unified memory none (no scaling check,
     the gate exits 77, never a pass);
  4. the verdict is refused (exit 1) when a width's coefficient of variation
     exceeds MAX_CV: the device was not quiet;
  5. a failed decode, a non-zero driver exit or a missing BURST line fails;
  6. one verdict per invocation; never re-run until it passes.
"""
import argparse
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
ROUNDS_TIMED = 5
MAX_CV = 0.05
SKIP_RC = 77
ROUTES = {
    "dng": {"repeat": 4, "files": ["image_samples/lossless_dng_sample.dng", "image_samples/bayer_conc_a.dng",
                                   "image_samples/bayer_conc_b.dng", "image_samples/lossy_dng_sample.dng"]},
    "raw": {"repeat": 16, "files": ["image_samples/raw_sample.arw"]},
}
REMOTE_ROOT = "/data/local/tmp/ceyx-throughput"
ANDROID_BUILD = "native/build-android/android-arm64"
BURST_RE = re.compile(r"^BURST threads=(\d+) decodes=(\d+) wall_ms=([0-9.]+)$", re.MULTILINE)
CAPABILITY_RE = re.compile(r"gpu\|ev=capability\|api=(\w+)\|.*?\|unified_memory=(\d)\|")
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


def sample(runner, route, width, log):
    spec = ROUTES[route]
    options = [str(width), "--prime", "1", "--repeat", str(spec["repeat"]), "--no-dump"]
    rc, text = runner.run(options, spec["files"])
    log.write(f"=== {route} width={width} rc={rc}\n{text}")
    burst = BURST_RE.search(text)
    if rc != 0 or burst is None:
        sys.exit(f"GATE throughput FAIL: {route} width={width} rc={rc} burst_line={'yes' if burst else 'no'}\n{text[-800:]}")
    return int(burst.group(2)) / (float(burst.group(3)) / 1000.0), text


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    target = ap.add_mutually_exclusive_group(required=True)
    target.add_argument("--adb-serial")
    target.add_argument("--local", action="store_true")
    ap.add_argument("--build-dir", help=f"repo-relative (default native/build, or {ANDROID_BUILD} with --adb-serial)")
    ap.add_argument("--android-ndk", default=os.environ.get("ANDROID_NDK_HOME"))
    ap.add_argument("--log", default="native/scripts/tmp/throughput_gate/gate.log", help="repo-relative")
    args = ap.parse_args(argv)
    runner = (Phone(args.adb_serial, args.build_dir or ANDROID_BUILD, args.android_ndk) if args.adb_serial
              else Local(args.build_dir or "native/build"))
    log_path = ROOT / args.log
    log_path.parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    need = None
    bad = 0
    with open(log_path, "w") as log:
        for route in ROUTES:
            samples = {1: [], 2: []}
            for round_index in range(ROUNDS_DISCARDED + ROUNDS_TIMED):
                for width in ((1, 2) if round_index % 2 == 0 else (2, 1)):
                    rate, text = sample(runner, route, width, log)
                    if need is None:
                        capability = CAPABILITY_RE.search(text)
                        if capability is None:
                            sys.exit("GATE throughput FAIL: the driver printed no capability line")
                        api, unified = capability.group(1), capability.group(2) == "1"
                        need = 1.3 if not unified else 1.2 if api == "vulkan" else 0.0
                        print(f"device api={api} unified_memory={int(unified)} required width2/width1="
                              f"{need if need else 'none'}", flush=True)
                    if round_index >= ROUNDS_DISCARDED:
                        samples[width].append(rate)
            medians = {w: statistics.median(s) for w, s in samples.items()}
            cvs = {w: statistics.pstdev(s) / medians[w] for w, s in samples.items()}
            ratio = medians[2] / medians[1]
            noisy = [w for w, cv in cvs.items() if cv > MAX_CV]
            ok = not noisy and (not need or ratio >= need)
            bad += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {route}: width1 median={medians[1]:.3f} img/s cv={cvs[1]:.3f} "
                  f"samples={[round(x, 3) for x in samples[1]]} | width2 median={medians[2]:.3f} img/s "
                  f"cv={cvs[2]:.3f} samples={[round(x, 3) for x in samples[2]]} | ratio={ratio:.3f} "
                  f"need>={need if need else 'none'}" + (f" | cv above {MAX_CV} at width {noisy}: device not quiet"
                                                          if noisy else ""), flush=True)
    seconds = time.monotonic() - started
    if not need and not bad:
        print(f"GATE throughput SKIP: no scaling requirement for this device ({seconds:.1f}s, log {args.log})")
        return SKIP_RC
    print(f"GATE throughput {'FAIL' if bad else 'PASS'} ({seconds:.1f}s, log {args.log})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
