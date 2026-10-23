#!/usr/bin/env python3
"""Throughput gate: images per second of the concurrent decode routes, judged
against this host's recorded baseline.

  run_parallel_bench.py --baseline native/tests/data/throughput_baseline.json \
      --dng-binary <test_concurrent_decode> --raw-binary <probe_concurrent_raw>
  run_parallel_bench.py --record ... --api metal --memory-model unified --commit <hash>

Pre-registered judging rules (written before any number was taken):
  1. throughput = images / wall seconds at widths 1, 2, 4; per (route, width)
     the MEDIAN of GATE_REPEATS timed runs after one discarded run;
  2. FAIL if a median is below min_ratio (0.95) x the host's recorded median
     (the file stores that floor next to the numbers);
  3. scaling check, from the host entry's api and memory_model: Vulkan needs
     width-2 >= 1.2 x width-1, a discrete-memory device needs >= 1.3 x;
     Metal with unified memory has no scaling check (the open second-client
     collapse is tracked in the baseline entry), and that is printed;
  4. a host with no baseline entry exits 77 (declared skip, never a pass);
  5. any failed decode FAILS the gate;
  6. one verdict per invocation, no re-run until pass;
  7. --record REFUSES to write a baseline whose coefficient of variation exceeds
     GATE_RECORD_MAX_CV (5%) in any row: that is how a non-quiet machine is
     detected. Baselines and verdicts are taken only in a quiet window.

The DNG route (test_concurrent_decode) is timed from its burst marker to
process exit; the RAW route (probe_concurrent_raw) prints its own wall_ms.
Both widths run inside ONE process (one process, N in-flight decode threads):
the property under test only manifests within one process.
"""
import argparse
import json
import os
import platform
import re
import statistics
import subprocess
import sys
import time

WALL_MS_RE = re.compile(r"wall_ms=([0-9.]+)")


GATE_WIDTHS = (1, 2, 4)
GATE_REPEATS = 5
GATE_MIN_RATIO = 0.95
GATE_SKIP_RC = 77
GATE_RECORD_MAX_CV = 0.05
BURST_MARKER = "[prime] done, burst starts now"
# Scaling thresholds by (api, memory_model); None = no scaling check.
GATE_SCALING = {("vulkan", "unified"): 1.2, ("vulkan", "discrete"): 1.3,
                ("metal", "discrete"): 1.3, ("metal", "unified"): None}
GATE_ROUTES = {
    "dng": {"driver": "test_concurrent_decode", "binary_flag": "dng_binary", "repeat": 8,
            "files": ["image_samples/lossless_dng_sample.dng", "image_samples/bayer_conc_a.dng",
                      "image_samples/bayer_conc_b.dng", "image_samples/lossy_dng_sample.dng"]},
    "raw": {"driver": "probe_concurrent_raw", "binary_flag": "raw_binary", "repeat": 16,
            "files": ["image_samples/raw_sample.arw"]},
}


def host_key():
    brand = ""
    if platform.system() == "Darwin":
        brand = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"],
                               capture_output=True, text=True).stdout.strip()
    return f"{platform.system()}-{platform.machine()}-{brand or platform.processor()}".replace(" ", "_")


def gate_sample(route, binary, width, out_dir, root):
    """One timed run. Returns (images_per_second or None, error text)."""
    spec = GATE_ROUTES[route]
    files = [os.path.join(root, f) for f in spec["files"]]
    if route == "dng":
        for name in os.listdir(out_dir):
            if name.startswith("decode_"):
                os.remove(os.path.join(out_dir, name))
        cmd = [binary, out_dir, str(width), "--prime", "1", "--repeat", str(spec["repeat"]), *files]
        count = len(files) * spec["repeat"]
        proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        burst_start = None
        tail = []
        for line in proc.stderr:
            if BURST_MARKER in line:
                burst_start = time.perf_counter()
            tail.append(line)
        proc.wait()
        end = time.perf_counter()
        if proc.returncode != 0 or burst_start is None:
            return None, f"rc={proc.returncode} burst_marker={'yes' if burst_start else 'no'}\n{''.join(tail[-10:])}"
        return count / (end - burst_start), ""
    cmd = [binary, str(width), *(files * spec["repeat"])]
    count = len(files) * spec["repeat"]
    proc = subprocess.run(cmd, capture_output=True, text=True,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    m = WALL_MS_RE.search(proc.stdout)
    if proc.returncode != 0 or not m:
        return None, f"rc={proc.returncode}\n{proc.stdout[-300:]}{proc.stderr[-500:]}"
    return count / (float(m.group(1)) / 1000.0), ""


def gate_measure(args, root):
    """{route: {width: [samples]}}, or exits 1 on a failed decode."""
    results = {}
    os.makedirs(args.workdir, exist_ok=True)
    for route in GATE_ROUTES:
        binary = getattr(args, GATE_ROUTES[route]["binary_flag"])
        if not binary or not os.path.isfile(binary):
            sys.exit(f"GATE throughput FAIL: {route} binary missing: {binary}")
        results[route] = {}
        for width in GATE_WIDTHS:
            samples = []
            for rep in range(GATE_REPEATS + 1):  # run 0 discarded
                rate, err = gate_sample(route, binary, width, args.workdir, root)
                if rate is None:
                    sys.exit(f"GATE throughput FAIL: {route} width={width} decode failed: {err}")
                if rep:
                    samples.append(rate)
            results[route][width] = samples
            print(f"throughput {route} width={width} img/s samples={[round(x, 2) for x in samples]}")
    return results


def gate_summary(samples):
    med = statistics.median(samples)
    return {"median_img_s": round(med, 3), "min_img_s": round(min(samples), 3),
            "max_img_s": round(max(samples), 3),
            "cv": round(statistics.pstdev(samples) / med, 4),
            "floor_img_s": round(med * GATE_MIN_RATIO, 3),
            "samples": [round(x, 3) for x in samples]}


def gate_judge(entry, measured):
    bad = 0
    for route, by_width in measured.items():
        for width, samples in by_width.items():
            recorded = entry["routes"][route]["widths"][str(width)]
            median = statistics.median(samples)
            ok = median >= recorded["floor_img_s"]
            bad += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {route} width={width} median={median:.2f} "
                  f"floor={recorded['floor_img_s']:.2f} (baseline {recorded['median_img_s']:.2f}, "
                  f"cv now {statistics.pstdev(samples) / median:.3f} recorded {recorded['cv']})")
        need = entry["scaling_min_two_lane_over_one"]
        if need is None:
            print(f"scaling {route}: check not enabled for api={entry['api']} memory_model={entry['memory_model']}")
        else:
            ratio = statistics.median(by_width[2]) / statistics.median(by_width[1])
            ok = ratio >= need
            bad += not ok
            print(f"{'ok  ' if ok else 'FAIL'} scaling {route}: width2/width1={ratio:.2f} need>={need}")
    return bad


def main(argv):
    ap = argparse.ArgumentParser(prog="run_parallel_bench.py")
    ap.add_argument("--baseline", required=True)
    ap.add_argument("--dng-binary")
    ap.add_argument("--raw-binary")
    ap.add_argument("--record", action="store_true", help="measure and write this host's baseline entry")
    ap.add_argument("--api", choices=("metal", "vulkan"), help="with --record")
    ap.add_argument("--memory-model", choices=("unified", "discrete"), help="with --record")
    ap.add_argument("--commit", help="with --record: commit the build came from")
    ap.add_argument("--workdir", default="native/scripts/tmp/throughput_gate")
    args = ap.parse_args(argv)
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    key = host_key()
    data = json.load(open(args.baseline)) if os.path.isfile(args.baseline) else {"hosts": {}}

    if args.record:
        if not (args.api and args.memory_model and args.commit):
            sys.exit("--record needs --api, --memory-model and --commit")
        measured = gate_measure(args, root)
        noisy = [f"{r} width={w} cv={gate_summary(x)['cv']}" for r, m in measured.items()
                 for w, x in m.items() if gate_summary(x)["cv"] > GATE_RECORD_MAX_CV]
        if noisy:
            print(f"RECORD REFUSED: spread above {GATE_RECORD_MAX_CV} - machine not quiet: {noisy}")
            return 1
        entry = {"recorded_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                 "commit": args.commit, "api": args.api, "memory_model": args.memory_model,
                 "runs_per_width": GATE_REPEATS, "protocol": f"median of {GATE_REPEATS} timed runs after 1 discarded run, one verdict per invocation, floor = min_ratio x recorded median, record refused if cv > {GATE_RECORD_MAX_CV}", "min_ratio": GATE_MIN_RATIO,
                 "scaling_min_two_lane_over_one": GATE_SCALING[(args.api, args.memory_model)],
                 "routes": {r: {"files": GATE_ROUTES[r]["files"], "repeat": GATE_ROUTES[r]["repeat"],
                                "widths": {str(w): gate_summary(s) for w, s in m.items()}}
                            for r, m in measured.items()}}
        data["hosts"][key] = entry
        json.dump(data, open(args.baseline, "w"), indent=2, sort_keys=True)
        open(args.baseline, "a").write("\n")
        print(f"recorded baseline for {key} -> {args.baseline}")
        return 0

    entry = data["hosts"].get(key)
    if entry is None:
        print(f"GATE throughput SKIP: no baseline entry for host {key} in {args.baseline}")
        return GATE_SKIP_RC
    bad = gate_judge(entry, gate_measure(args, root))
    print(f"GATE throughput {'FAIL' if bad else 'PASS'} host={key}")
    return 1 if bad else 0



if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
