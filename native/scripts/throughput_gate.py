#!/usr/bin/env python3
"""Concurrent-decode throughput gate: two decode lanes against one, per route.

Not part of the test suite (run_tests.py never calls it); run it by hand, one
route per invocation on the phone (each invocation stays under 40 s):

  python3 native/scripts/throughput_gate.py --adb-serial <serial> --route dng-large
  python3 native/scripts/throughput_gate.py --adb-serial <serial> --route dng-small
  python3 native/scripts/throughput_gate.py --adb-serial <serial> --route raw
  python3 native/scripts/throughput_gate.py --local                 # this host, every route

Phone prerequisite (Android build of the driver):
  python3 native/scripts/build_native_watchdog.py --platform android \\
      --target test_concurrent_decode_android --cmake-arg=-DDNG_ENABLE_HEIF=OFF \\
      --cmake-arg=-DCEYX_ENABLE_JXL=OFF

Judging rules (fixed before any number was taken):
  1. one test_concurrent_decode process per route: one untimed prime decode,
     then RUNS rounds of one free-running decode segment at width 1 and one
     at width 2 (no output dumps), the order flipped every round so slow
     drift hits both widths alike. Lanes run free inside a segment; the two
     lanes may run in lock-step (both kernels on the GPU at once) or drift
     apart, and both phases belong to the designed concurrent behaviour;
  2. per run (round) and width: rate = segment decodes / segment wall time,
     from the driver's decode completion times; only the first window of the
     first segment of each width is left out (first-use growth of the lane);
     ratio = width-2 rate / width-1 rate of the same round;
  3. verdict: median ratio over the runs >= the device requirement
     (capability line: discrete memory 1.3, Vulkan unified memory 1.2, Metal
     unified memory none);
  3a. every width's median rate >= MIN_BASELINE_RATIO x this device's
     baseline for the route (throughput_baseline.json, keyed by
     api|device|memory model): the median over MIN_BASELINE_RUNS --record
     invocations of one commit, each started below the temperature limit
     with the route passing; fewer recorded runs exit 77 (never a pass);
  3b. a phone invocation starts only at or below START_TEMPERATURE_LIMIT_C
     (HAL CPU/GPU temperature); above it the gate exits 1 at once, naming the
     measured and the required temperature (no waiting inside the gate);
  3c. every window of `window` consecutive completions finishes within
     SAMPLE_LIMIT_MS (per-window rates are printed for diagnosis);
  4. REFUSED (exit 1, no verdict, may be started again) when the coefficient
     of variation (population stdev / mean) of the per-run ratios or of a
     width's per-run rates exceeds MAX_CV. On a phone the refusal lists the
     system events logged in the route's window (package installs, alarms,
     process starts); a refusal with no listed event points at the decoder;
  5. a failed decode, a non-zero driver exit or a missing COMPLETIONS line fails;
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

RUNS = 3
MAX_CV = 0.05
SAMPLE_LIMIT_MS = 1000  # user ruling 2026-10-24: every single check finishes within 1 s
SKIP_RC = 77
# window = decodes per diagnostic window at {width: n}, sized so a window stays under 1 s on the Mali
# phone (the four DNG files in one width-1 sample took 1007 ms, so the DNG corpus is two routes);
# segment = decodes per free-running segment at {width: n}, about 5 s on that phone (the lanes hold one
# phase, lock-step or drifted, for seconds: 2.5 s segments gave per-run cv 5.2%), a multiple of
# both the window and the file count.
ROUTES = {
    "dng-large": {"window": {1: 2, 2: 4}, "segment": {1: 20, 2: 32},
                  "files": ["image_samples/lossless_dng_sample.dng", "image_samples/lossy_dng_sample.dng"]},
    "dng-small": {"window": {1: 2, 2: 4}, "segment": {1: 24, 2: 40},
                  "files": ["image_samples/bayer_conc_a.dng", "image_samples/bayer_conc_b.dng"]},
    "raw": {"window": {1: 4, 2: 4}, "segment": {1: 32, 2: 48}, "files": ["image_samples/raw_sample.arw"]},
}
REMOTE_ROOT = "/data/local/tmp/ceyx-throughput"
ANDROID_BUILD = "native/build-android/android-arm64"
# Not anchored: the driver's stdout and stderr share one stream and may join mid-line.
COMPLETIONS_RE = re.compile(r"COMPLETIONS index=(\d+) threads=(\d+) ms=([0-9.,]+)")
CAPABILITY_RE = re.compile(r"gpu\|ev=capability\|api=(\w+)\|device=([^|]*)\|.*?\|unified_memory=(\d)\|")
BASELINE_PATH = ROOT / "native/scripts/throughput_baseline.json"
MIN_BASELINE_RATIO = 0.95  # contract: concurrent throughput no worse than 0.95 x the recorded baseline
MIN_BASELINE_RUNS = 5
# Mali-G925 phone: 34-36 C idle, 48-55 C after one invocation, back to idle in ~80 s (ROOT_CAUSE.md 4b).
START_TEMPERATURE_LIMIT_C = 40.0
# System events that steal CPU/GPU time from the decodes (logcat -v epoch lines).
INTERFERENCE_RE = re.compile(r"package\.install|PackageInterceptActivity|AlarmManager|Start proc|dex2oat")
HAL_TEMPERATURE_RE = re.compile(r"Temperature\{mValue=([0-9.]+), mType=\d+, mName=(CPU|GPU),")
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

    def clock(self):
        return None

    def events(self, since, until):
        return []

    def temperature(self):
        return None  # ponytail: no host temperature reading; add an OS adapter when a host baseline drifts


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

    def clock(self):
        """Device clock, epoch seconds."""
        proc = subprocess.run([*self.adb, "shell", "date +%s"], capture_output=True, text=True, creationflags=NO_WINDOW)
        if proc.returncode != 0 or not proc.stdout.strip().isdigit():
            sys.exit(f"GATE throughput FAIL: cannot read the device clock: {proc.stdout}{proc.stderr}")
        return int(proc.stdout.strip())

    def events(self, since, until):
        """Interference lines logged between two device clock readings (one second of slack each side)."""
        proc = subprocess.run([*self.adb, "logcat", "-d", "-v", "epoch", "-T", f"{since - 1}.000"],
                              capture_output=True, text=True, creationflags=NO_WINDOW)
        if proc.returncode != 0:
            sys.exit(f"GATE throughput FAIL: adb logcat rc={proc.returncode}: {proc.stderr}")
        return [line.strip() for line in proc.stdout.splitlines()
                if INTERFERENCE_RE.search(line) and float(line.split()[0]) <= until + 1]

    def temperature(self):
        """Hottest current HAL CPU/GPU temperature in C (dumpsys thermalservice)."""
        proc = subprocess.run([*self.adb, "shell", "dumpsys thermalservice"], capture_output=True, text=True,
                              creationflags=NO_WINDOW)
        current = proc.stdout.split("Current temperatures from HAL:")[-1].split("Current cooling devices")[0]
        values = [float(v) for v, _ in HAL_TEMPERATURE_RE.findall(current)]
        if proc.returncode != 0 or not values:
            sys.exit(f"GATE throughput FAIL: no HAL CPU/GPU temperature from dumpsys thermalservice "
                     f"(rc={proc.returncode})")
        return max(values)


def cv(values):
    return statistics.pstdev(values) / statistics.mean(values)


def measure(runner, route, log):
    """Per-run rates {width: [img/s]} in round order, all timed window walls (ms), and the driver output."""
    spec = ROUTES[route]
    count = len(spec["files"])
    if any(n % count or n % spec["window"][w] for w, n in spec["segment"].items()):
        sys.exit(f"GATE throughput FAIL: {route} segments {spec['segment']} not a multiple of files and windows")
    options = ["2", "--prime", "1", "--no-dump", "--alternate-rounds", str(RUNS),
               "--repeat", str(spec["segment"][1] // count), "--wide-repeat", str(spec["segment"][2] // count)]
    rc, text = runner.run(options, spec["files"])
    log.write(f"=== {route} rc={rc}\n{text}")
    segments = COMPLETIONS_RE.findall(text)
    if rc != 0 or len(segments) != 2 * RUNS:
        sys.exit(f"GATE throughput FAIL: {route} rc={rc} completion lines {len(segments)} of {2 * RUNS}\n{text[-800:]}")
    rates = {1: [], 2: []}
    walls = []
    for _, width_text, times_text in segments:
        width = int(width_text)
        times = [0.0] + [float(t) for t in times_text.split(",")]
        n, total = spec["window"][width], spec["segment"][width]
        if len(times) - 1 != total:
            sys.exit(f"GATE throughput FAIL: {route} width={width} {len(times) - 1} completions, expected {total}")
        first = n if not rates[width] else 0  # first segment of this width: leave out its first window
        rates[width].append((total - first) / ((times[total] - times[first]) / 1000.0))
        window_walls = [times[k + n] - times[k] for k in range(first, total, n)]
        walls += window_walls
        log.write(f"WINDOWS {route} width={width} img/s={[round(n / (w / 1000.0), 3) for w in window_walls]}\n")
    return rates, walls, text


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    target = ap.add_mutually_exclusive_group(required=True)
    target.add_argument("--adb-serial")
    target.add_argument("--local", action="store_true")
    ap.add_argument("--route", action="append", choices=list(ROUTES), help="repeatable (default: every route)")
    ap.add_argument("--build-dir", help=f"repo-relative (default native/build, or {ANDROID_BUILD} with --adb-serial)")
    ap.add_argument("--android-ndk", default=os.environ.get("ANDROID_NDK_HOME"))
    ap.add_argument("--log", default="native/scripts/tmp/throughput_gate/gate.log", help="repo-relative")
    ap.add_argument("--record", action="store_true",
                    help=f"add this invocation to the baseline runs in {BASELINE_PATH.relative_to(ROOT)} "
                         "(refused unless every route passes)")
    args = ap.parse_args(argv)
    routes = args.route or list(ROUTES)
    runner = (Phone(args.adb_serial, args.build_dir or ANDROID_BUILD, args.android_ndk) if args.adb_serial
              else Local(args.build_dir or "native/build"))
    start_temperature = runner.temperature()
    if start_temperature is not None and start_temperature > START_TEMPERATURE_LIMIT_C:
        print(f"GATE throughput FAIL: device at {start_temperature:.1f} C, a run must start at or below "
              f"{START_TEMPERATURE_LIMIT_C:.1f} C; let it cool, then start again")
        return 1
    print(f"start temperature {start_temperature if start_temperature is not None else 'not read'} C "
          f"(limit {START_TEMPERATURE_LIMIT_C}), routes {routes}", flush=True)
    baselines = json.loads(BASELINE_PATH.read_text()) if BASELINE_PATH.is_file() else {}
    log_path = ROOT / args.log
    log_path.parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    need = key = None
    entry = {}
    bad = refused = 0
    recorded = {}
    with open(log_path, "w") as log:
        for route in routes:
            window_start = runner.clock()
            rates, walls, text = measure(runner, route, log)
            window_end = runner.clock()
            if key is None:
                capability = CAPABILITY_RE.search(text)
                if capability is None:
                    sys.exit("GATE throughput FAIL: the driver printed no capability line")
                api, device, unified = capability.group(1), capability.group(2), capability.group(3) == "1"
                key = f"{api}|{device}|{'unified' if unified else 'discrete'}"
                need = 1.3 if not unified else 1.2 if api == "vulkan" else 0.0
                entry = baselines.get(key, {})
                print(f"device {key} required width2/width1={need if need else 'none'}", flush=True)
            ratios = [two / one for one, two in zip(rates[1], rates[2])]
            ratio = statistics.median(ratios)
            medians = {w: statistics.median(r) for w, r in rates.items()}
            cvs = {"ratio": cv(ratios), "width1": cv(rates[1]), "width2": cv(rates[2])}
            noisy = [name for name, value in cvs.items() if value > MAX_CV]
            route_base = entry.get(route, {})
            base = None if args.record else route_base.get("median")
            below = [w for w in medians if base is not None and medians[w] < MIN_BASELINE_RATIO * base[str(w)]]
            slowest_ms = max(walls)
            failed = bool(below) or slowest_ms > SAMPLE_LIMIT_MS or bool(need and ratio < need)
            bad += failed
            refused += bool(noisy) and not failed
            status = "FAIL" if failed else "REFUSED" if noisy else "ok  "
            recorded[route] = {str(w): round(m, 3) for w, m in medians.items()}
            print(f"{status} {route}: per-run ratios {[round(x, 3) for x in ratios]} median={ratio:.3f} "
                  f"need>={need if need else 'none'} | width1 img/s {[round(x, 3) for x in rates[1]]} "
                  f"| width2 img/s {[round(x, 3) for x in rates[2]]} | cv " + " ".join(
                      f"{name}={value:.3f}" for name, value in cvs.items())
                  + f" | slowest window {slowest_ms:.0f} ms (limit {SAMPLE_LIMIT_MS})"
                  + (f" | baseline {base} floor x{MIN_BASELINE_RATIO}" if base else
                     f" | baseline runs {len(route_base.get('runs', []))} of {MIN_BASELINE_RUNS}")
                  + (f" | below the baseline floor at width {below}" if below else "")
                  + (f" | cv above {MAX_CV}: {noisy}, not quiet" if noisy else ""), flush=True)
            if noisy and window_start is not None:
                events = runner.events(window_start, window_end)
                print(f"  system events in this route's window: {len(events)}"
                      + ("" if events else " (none: suspect the decoder)"), flush=True)
                for line in events[:20]:
                    print(f"    {line}", flush=True)
    seconds = time.monotonic() - started
    end_temperature = runner.temperature()
    print(f"end temperature {end_temperature if end_temperature is not None else 'not read'} C", flush=True)
    if args.record:
        if bad or refused:
            print(f"RECORD REFUSED: a route failed or was not quiet ({seconds:.1f}s, log {args.log})")
            return 1
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True).stdout.strip()
        device_entry = baselines.setdefault(key, {})
        for route, medians in recorded.items():
            runs = [r for r in device_entry.get(route, {}).get("runs", []) if r["commit"] == commit]
            runs.append({"commit": commit, "recorded_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                         "start_temperature_c": start_temperature, "end_temperature_c": end_temperature,
                         "img_per_s": medians})
            device_entry[route] = {"runs": runs}
            if len(runs) >= MIN_BASELINE_RUNS:
                device_entry[route]["median"] = {w: round(statistics.median(r["img_per_s"][w] for r in runs), 3)
                                                 for w in ("1", "2")}
            print(f"RECORDED {route} run {len(runs)} of {MIN_BASELINE_RUNS} at {commit[:8]}"
                  + (f"; baseline {device_entry[route]['median']}" if "median" in device_entry[route] else ""))
        BASELINE_PATH.write_text(json.dumps(baselines, indent=2, sort_keys=True) + "\n")
        print(f"({seconds:.1f}s, log {args.log})")
        return 0
    if refused and not bad:
        print(f"GATE throughput REFUSED: no verdict, a route was not quiet; start again ({seconds:.1f}s, log {args.log})")
        return 1
    if not bad and any("median" not in entry.get(route, {}) for route in routes):
        print(f"GATE throughput SKIP: a route has fewer than {MIN_BASELINE_RUNS} baseline runs; record them with "
              f"--record ({seconds:.1f}s, log {args.log})")
        return SKIP_RC
    print(f"GATE throughput {'FAIL' if bad else 'PASS'} routes {routes} ({seconds:.1f}s, log {args.log})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
