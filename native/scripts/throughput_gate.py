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
     then four continuous decode segments, widths 1, 2, 2, 1 (no output
     dumps), so slow drift (thermal) hits both widths alike; within a segment
     the lanes run free;
  2. one sample = one window of `window` consecutive decode completions in a
     segment; throughput = window decodes / window wall time. The first
     window of every segment is discarded: it holds first-use growth and, at
     width 2, the lanes' lock-step start (both kernels on the GPU at once), a
     burst artifact the app's continuous stream does not have. A timed
     window over SAMPLE_LIMIT_MS fails the route;
  3. ratio = median(width 2) / median(width 1) over the timed rounds;
     required ratio from the device's capability line: discrete memory 1.3,
     Vulkan unified memory 1.2, Metal unified memory none;
  3b. every width's median >= MIN_BASELINE_RATIO x this device's baseline
     (throughput_baseline.json, keyed by api|device|memory model): the median
     over MIN_BASELINE_RUNS --record runs of one commit, each started below
     the temperature limit with every route passing; a device with fewer
     recorded runs exits 77 (never a pass);
  3c. a phone run starts only at or below START_TEMPERATURE_LIMIT_C (HAL
     CPU/GPU temperature): above it the gate exits 1 at once, naming the
     measured and the required temperature (no waiting inside the gate);
     the SoC heats ~15 C during one run, so a hot start lowers every rate;
  3d. the route order rotates between runs (--rotation, default the clock
     minute), so no route is always measured hottest;
  4. the verdict is refused (exit 1, "REFUSED") when a width's coefficient
     of variation (population stdev / median) exceeds MAX_CV: a few slow
     bursts that leave the median alone (an intermittent stall) still refuse
     the run. On a phone the refusal lists the system events logged in that
     route's window (package installs, alarms, process starts), so an outside
     cause is visible; a refusal with no listed event points at the decoder.
     A refused run produced no verdict and may be started again;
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

WINDOWS_TIMED = 4  # per segment; two segments per width, so 8 samples per width
MAX_CV = 0.05
SAMPLE_LIMIT_MS = 1000  # user ruling 2026-10-24: every single check finishes within 1 s
SKIP_RC = 77
# Windows are sized so every sample stays under 1 s on the Mali phone (each decode <= 500 ms); the
# four DNG files in one width-1 sample took 1007 ms (gate_run2.out), so the DNG corpus is two routes.
# window = decodes per sample at {width: n}; a segment is (1 + WINDOWS_TIMED) windows.
ROUTES = {
    "dng-large": {"window": {1: 2, 2: 4},
                  "files": ["image_samples/lossless_dng_sample.dng", "image_samples/lossy_dng_sample.dng"]},
    "dng-small": {"window": {1: 2, 2: 4},
                  "files": ["image_samples/bayer_conc_a.dng", "image_samples/bayer_conc_b.dng"]},
    "raw": {"window": {1: 4, 2: 4}, "files": ["image_samples/raw_sample.arw"]},
}
REMOTE_ROOT = "/data/local/tmp/ceyx-throughput"
ANDROID_BUILD = "native/build-android/android-arm64"
# Not anchored: the driver's stdout and stderr share one stream and may join mid-line.
COMPLETIONS_RE = re.compile(r"COMPLETIONS index=(\d+) threads=(\d+) ms=([0-9.,]+)")
CAPABILITY_RE = re.compile(r"gpu\|ev=capability\|api=(\w+)\|device=([^|]*)\|.*?\|unified_memory=(\d)\|")
BASELINE_PATH = ROOT / "native/scripts/throughput_baseline.json"
MIN_BASELINE_RATIO = 0.95  # contract: concurrent throughput no worse than 0.95 x the recorded baseline
MIN_BASELINE_RUNS = 5
# Mali-G925 phone: 34-36 C idle, ~51 C after one run, back to idle in ~80 s (ROOT_CAUSE.md 4b).
START_TEMPERATURE_LIMIT_C = 40.0
# System events that steal CPU/GPU time from the bursts (logcat -v epoch lines).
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


def measure(runner, route, log):
    """{width: [(img/s, wall ms)]} over the timed windows of one driver process, plus its output."""
    spec = ROUTES[route]
    windows = 1 + WINDOWS_TIMED
    per_segment = {w: n * windows for w, n in spec["window"].items()}
    if any(n % len(spec["files"]) for n in per_segment.values()):
        sys.exit(f"GATE throughput FAIL: {route} segment sizes {per_segment} are not a multiple of its files")
    options = ["2", "--prime", "1", "--no-dump", "--alternate-rounds", "2",
               "--repeat", str(per_segment[1] // len(spec["files"])),
               "--wide-repeat", str(per_segment[2] // len(spec["files"]))]
    rc, text = runner.run(options, spec["files"])
    log.write(f"=== {route} rc={rc}\n{text}")
    segments = COMPLETIONS_RE.findall(text)
    if rc != 0 or len(segments) != 4:
        sys.exit(f"GATE throughput FAIL: {route} rc={rc} completion lines {len(segments)} of 4\n{text[-800:]}")
    samples = {1: [], 2: []}
    for _, width_text, times_text in segments:
        width = int(width_text)
        times = [0.0] + [float(t) for t in times_text.split(",")]
        if len(times) - 1 != per_segment[width]:
            sys.exit(f"GATE throughput FAIL: {route} width={width} {len(times) - 1} completions, "
                     f"expected {per_segment[width]}")
        n = spec["window"][width]
        for k in range(1, windows):  # window 0 discarded
            wall_ms = times[(k + 1) * n] - times[k * n]
            samples[width].append((n / (wall_ms / 1000.0), wall_ms))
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
                    help=f"add this run to the device's baseline runs in {BASELINE_PATH.relative_to(ROOT)} "
                         "(refused unless every route passes)")
    ap.add_argument("--rotation", type=int, help="route order rotation (default: clock minute)")
    args = ap.parse_args(argv)
    runner = (Phone(args.adb_serial, args.build_dir or ANDROID_BUILD, args.android_ndk) if args.adb_serial
              else Local(args.build_dir or "native/build"))
    start_temperature = runner.temperature()
    if start_temperature is not None and start_temperature > START_TEMPERATURE_LIMIT_C:
        print(f"GATE throughput FAIL: device at {start_temperature:.1f} C, a run must start at or below "
              f"{START_TEMPERATURE_LIMIT_C:.1f} C; let it cool, then start again")
        return 1
    rotation = (int(time.time() // 60) if args.rotation is None else args.rotation) % len(ROUTES)
    order = list(ROUTES)[rotation:] + list(ROUTES)[:rotation]
    print(f"start temperature {start_temperature if start_temperature is not None else 'not read'} C "
          f"(limit {START_TEMPERATURE_LIMIT_C}), route order {order}", flush=True)
    baselines = json.loads(BASELINE_PATH.read_text()) if BASELINE_PATH.is_file() else {}
    log_path = ROOT / args.log
    log_path.parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    need = key = None
    entry = {}
    bad = refused = 0
    recorded = {}
    with open(log_path, "w") as log:
        for route in order:
            window_start = runner.clock()
            measured, text = measure(runner, route, log)
            window_end = runner.clock()
            if key is None:
                capability = CAPABILITY_RE.search(text)
                if capability is None:
                    sys.exit("GATE throughput FAIL: the driver printed no capability line")
                api, device, unified = capability.group(1), capability.group(2), capability.group(3) == "1"
                key = f"{api}|{device}|{'unified' if unified else 'discrete'}"
                need = 1.3 if not unified else 1.2 if api == "vulkan" else 0.0
                entry = baselines.get(key, {})
                print(f"device {key} required width2/width1={need if need else 'none'} "
                      f"baseline runs={len(entry.get('runs', []))} of {MIN_BASELINE_RUNS}", flush=True)
            samples = {w: [rate for rate, _ in s] for w, s in measured.items()}
            slowest_ms = max(wall for s in measured.values() for _, wall in s)
            medians = {w: statistics.median(s) for w, s in samples.items()}
            cvs = {w: statistics.pstdev(s) / medians[w] for w, s in samples.items()}
            ratio = medians[2] / medians[1]
            noisy = [w for w, cv in cvs.items() if cv > MAX_CV]
            base = None if args.record else entry.get("routes", {}).get(route)
            below = [w for w in medians if base is not None and medians[w] < MIN_BASELINE_RATIO * base[str(w)]]
            failed = bool(below) or slowest_ms > SAMPLE_LIMIT_MS or bool(need and ratio < need)
            bad += failed
            refused += bool(noisy) and not failed
            status = "FAIL" if failed else "REFUSED" if noisy else "ok  "
            recorded[route] = {str(w): round(m, 3) for w, m in medians.items()}
            print(f"{status} {route}: width1 median={medians[1]:.3f} img/s cv={cvs[1]:.3f} "
                  f"samples={[round(x, 3) for x in samples[1]]} | width2 median={medians[2]:.3f} img/s "
                  f"cv={cvs[2]:.3f} samples={[round(x, 3) for x in samples[2]]} | ratio={ratio:.3f} "
                  f"need>={need if need else 'none'} | slowest sample {slowest_ms:.0f} ms (limit {SAMPLE_LIMIT_MS})"
                  + (f" | baseline {base} floor x{MIN_BASELINE_RATIO}" if base else "")
                  + (f" | below the baseline floor at width {below}" if below else "")
                  + (f" | cv above {MAX_CV} at width {noisy}: not quiet" if noisy else ""), flush=True)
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
        runs = [r for r in baselines.get(key, {}).get("runs", []) if r["commit"] == commit]
        runs.append({"commit": commit, "recorded_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                     "start_temperature_c": start_temperature, "end_temperature_c": end_temperature,
                     "route_order": order, "routes": recorded})
        entry = {"runs": runs}
        if len(runs) >= MIN_BASELINE_RUNS:
            entry["routes"] = {route: {w: round(statistics.median(r["routes"][route][w] for r in runs), 3)
                                       for w in ("1", "2")} for route in ROUTES}
        baselines[key] = entry
        BASELINE_PATH.write_text(json.dumps(baselines, indent=2, sort_keys=True) + "\n")
        print(f"RECORDED run {len(runs)} of {MIN_BASELINE_RUNS} for {key} at {commit[:8]}"
              + (f"; baseline = median of {len(runs)} runs: {entry['routes']}" if "routes" in entry else "")
              + f" ({seconds:.1f}s, log {args.log})")
        return 0
    if refused and not bad:
        print(f"GATE throughput REFUSED: no verdict, a route was not quiet; start again ({seconds:.1f}s, log {args.log})")
        return 1
    if not bad and "routes" not in entry:
        print(f"GATE throughput SKIP: {key} has {len(entry.get('runs', []))} of {MIN_BASELINE_RUNS} baseline runs; "
              f"record them with --record ({seconds:.1f}s, log {args.log})")
        return SKIP_RC
    print(f"GATE throughput {'FAIL' if bad else 'PASS'} ({seconds:.1f}s, log {args.log})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
