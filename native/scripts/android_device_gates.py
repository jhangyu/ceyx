#!/usr/bin/env python3
"""Library-level GPU gates on an attached Android device (the Vulkan host).

Runs on the development host, drives the phone over adb. Every case runs in the
default mode and in the forced-discrete mode (CEYX_GPU_MEMORY_MODEL=discrete,
read by native/src/pipeline/gpu_capability.cpp) and prints its own line:
    CASE <case> mode=<mode> RC=<rc> log=<path>
Exit code: 0 when every case is 0; 77 (declared skip, reason printed) when no
authorized device is attached; otherwise 1.

Cases:
  matrix       native/tests/run_decode_matrix.py --platform android
               (test_decode, FFI harness and device hand-off cases).
  bit-exact    native/tests/run_gpu_gates.py bit-exact judging; natural and
               forced children are gpu_gate_device_driver_android on the device.
               Compares the two modes itself, so it runs once (mode=both).
  idle-memory  native/tests/run_gpu_gates.py idle-memory judging, both modes (mode=both); device memory
               in use = the process's total in `dumpsys gpu --gpumem` (Android
               GPU memory accounting; the Mali driver lacks VK_EXT_memory_budget).
  transfer-bytes
               native/tests/run_gpu_gates.py transfer-bytes judging and its
               expectation table; natural and forced children are the driver's
               transfer mode on the device. Judges both modes itself (mode=both).
  throughput   native/tests/run_parallel_bench.py measurement and judging,
               binaries test_concurrent_decode_android / probe_concurrent_raw_android.
  reference    only with --reference-build-dir (another checkout's Android build):
               this build and the reference build each decode REFERENCE_SAMPLES
               once per mode with dng_ffi_harness_android; the pulled outputs
               and exit codes must be byte-identical (mode=both).
  kernels, stage4-oriented, stage4-yuv420
               the Android builds of ceyx_kernel_tests, test_stage4_oriented
               and test_stage4_yuv420_output, run on the device. stage4-yuv420
               runs in each mode; kernels and stage4-oriented never select a GPU
               device, cannot see the override, and run in the default mode only.
               Exit 0 plus the host runner's pass line (or a "[<X> SUMMARY]
               executed=<n>" line with n > 0) passes.

Setup, done once per run: the adb serial (--serial, required when more than
one authorized device is attached: two phones never turn into a guess), the
Android build of every target (--build) and one push of every binary and sample.

Pre-registered rules added by this runner (each gate's own rules stay in its
script and are reused unchanged):
  1. A matrix, idle-memory, throughput or stage4-yuv420 case FAILS unless its device output
     holds a capability line ("gpu|ev=capability|") with api=vulkan, and in the
     discrete mode also override=discrete and unified_memory=0: otherwise the
     mode under test was not exercised.
  2. throughput: the baseline key is Android-<model>-<soc>. Without a baseline
     entry the floor check is a declared skip; the scaling check still judges
     with run_parallel_bench.GATE_SCALING[("vulkan", effective memory model)],
     the memory model read from the capability line. Scaling fail -> 1, else 77.
  3. throughput: the DNG route's burst-to-exit time is taken on the host, so
     it includes one adb stream round trip per run.

Device directory: /data/local/tmp/ceyx-gates (removed at the end unless --keep;
every run pushes everything again, so nothing has to stay on the device).
"""
import argparse
import json
import os
import re
import shlex
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "native" / "tests"))
import run_decode_matrix  # noqa: E402
import run_gpu_gates  # noqa: E402
import run_parallel_bench  # noqa: E402
import run_tests  # noqa: E402

SKIP_RC = 77
REMOTE_ROOT = "/data/local/tmp/ceyx-gates"
ENV_NAME = "CEYX_GPU_MEMORY_MODEL"
# Vulkan pipeline cache file, one per run (REMOTE_ROOT is removed at the end): every device process reuses it.
PIPELINE_CACHE = f"DNG_VK_PIPELINE_CACHE_PATH={REMOTE_ROOT}/vk_pipeline_cache.bin"
CAPABILITY_MARK = "gpu|ev=capability|"
MODES = ("default", "discrete")
BUILD_DIR_DEFAULT = "native/build-android/android-arm64"
DRIVER = "gpu_gate_device_driver_android"
# Plain on-device test binaries: case -> (binary, argv after it, repo-relative paths mapped to the device).
DEVICE_TESTS = {
    "kernels": ("ceyx_kernel_tests_android", ()),
    "stage4-oriented": ("test_stage4_oriented_android", ("image_samples/lossless_dng_sample.dng", "--repeat", "1")),
    "stage4-yuv420": ("test_stage4_yuv420_output_android", ()),
}
# Samples the device tests open by repo-relative path; they run from REMOTE_ROOT, where stage() pushes them.
DEVICE_TEST_SAMPLES = ("image_samples/lossless_dng_sample.dng", "image_samples/lossy_dng_sample.dng",
                       "image_samples/raw_sample.arw", "image_samples/raw_corpus/fuji_xt3.raf",
                       "image_samples/raw_corpus/sigma_sd_quattro_h_23.x3f")
# Device tests that select a GPU device, so they read CEYX_GPU_MEMORY_MODEL (gpu_capability.cpp) and
# print the capability line rule 1 checks: they run in every mode. kernels and stage4-oriented never
# select a device (the override does not reach them), so they run in the default mode only.
MODE_READING_DEVICE_TESTS = ("stage4-yuv420",)
# The reference case: each sample decoded on the device by this build and by --reference-build-dir.
REFERENCE_HARNESS = "dng_ffi_harness_android"
REFERENCE_REMOTE = f"{REMOTE_ROOT}/reference-build"
REFERENCE_SAMPLES = ("image_samples/lossless_dng_sample.dng", "image_samples/lossy_dng_sample.dng",
                     "image_samples/batch_run_samples/2025-12-07-17-16-07.dng", "image_samples/bayer_conc_a.dng",
                     "image_samples/bayer_conc_b.dng", "image_samples/raw_sample.arw",
                     "image_samples/raw_corpus/fuji_xt5.raf")
CASES = ("matrix", "bit-exact", "idle-memory", "transfer-bytes", "throughput", *DEVICE_TESTS, "reference")
DEFAULT_CASES = tuple(case for case in CASES if case != "reference")  # reference runs when its build dir is given
BOTH_MODE_CASES = ("bit-exact", "idle-memory", "transfer-bytes", "reference")  # the case runs both modes itself
TARGETS = ("dng_decoder_native", "test_decode_android", "dng_ffi_harness_android",
           "test_device_handoff_android", "probe_concurrent_raw_android",
           "test_concurrent_decode_android", DRIVER, *(binary for binary, _args in DEVICE_TESTS.values()))
OWN_BINARIES = (DRIVER, "test_concurrent_decode_android", "probe_concurrent_raw_android",
                *(binary for binary, _args in DEVICE_TESTS.values()))
SUMMARY_RE = re.compile(r"^\[[^\]]+ SUMMARY\] executed=(\d+)", re.MULTILINE)
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


class Device:
    """adb access to one device; local repo paths map to REMOTE_ROOT/<same relative path>."""

    def __init__(self, adb, serial, build_dir):
        self.adb, self.serial, self.build_dir = adb, serial, build_dir
        self.forced = False  # applies CEYX_GPU_MEMORY_MODEL=discrete to every launch

    def remote(self, path):
        # abspath, not resolve(): sample files may be symlinks into another checkout.
        return f"{REMOTE_ROOT}/{Path(os.path.relpath(os.path.abspath(path), ROOT)).as_posix()}"

    def adb_cmd(self, *args):
        return [self.adb, "-s", self.serial, *args]

    def shell(self, command, check=True):
        proc = subprocess.run(self.adb_cmd("shell", command), capture_output=True, text=True,
                              creationflags=NO_WINDOW)
        if check and proc.returncode != 0:
            raise RuntimeError(f"adb shell failed rc={proc.returncode}: {command}\n{proc.stdout}{proc.stderr}")
        return proc

    def push(self, local):
        self.shell(f"mkdir -p {shlex.quote(os.path.dirname(self.remote(local)))}")
        proc = subprocess.run(self.adb_cmd("push", str(local), self.remote(local)), capture_output=True,
                              text=True, creationflags=NO_WINDOW)
        if proc.returncode != 0:
            raise RuntimeError(f"adb push failed: {local}\n{proc.stdout}{proc.stderr}")

    def launch_command(self, argv, forced=None, cwd=None):
        """Shell text that runs a local binary path (mapped) with mapped path arguments,
        from cwd (default: the device build directory)."""
        forced = self.forced if forced is None else forced
        lib_dir = self.remote(self.build_dir)
        mapped = [self.remote(a) if os.path.isabs(str(a)) and Path(os.path.abspath(a)).is_relative_to(ROOT)
                  else str(a) for a in argv]
        env = f"export {PIPELINE_CACHE} ; " + (f"export {ENV_NAME}=discrete ; " if forced else "")
        return (f"cd {shlex.quote(cwd or lib_dir)} ; export LD_LIBRARY_PATH={shlex.quote(lib_dir)} ; {env}"
                + " ".join(shlex.quote(m) for m in mapped))

    def wait_exit(self, binary):
        run_decode_matrix._adb_wait_process_exit(self.adb, self.serial, os.path.basename(binary))


def authorized_serials(adb):
    if not adb:
        return []
    try:
        serials, _raw = run_decode_matrix._parse_attached_devices(adb)
    except (RuntimeError, OSError):
        return []
    return serials


def capability_lines(text):
    return [line[line.index(CAPABILITY_MARK):] for line in text.splitlines() if CAPABILITY_MARK in line]


def mode_exercised(text, mode):
    """Rule 1. Returns (ok, reason)."""
    lines = capability_lines(text)
    vulkan = [l for l in lines if "|api=vulkan|" in l]
    if not vulkan:
        return False, f"no capability line with api=vulkan ({len(lines)} capability lines)"
    if mode == "discrete" and not any("|override=discrete" in l and "|unified_memory=0|" in l for l in vulkan):
        return False, "no capability line with override=discrete and unified_memory=0"
    return True, vulkan[0]


# ---------------------------------------------------------------------------
# bit-exact and idle-memory: run_gpu_gates.py judging, children on the device.
# ---------------------------------------------------------------------------

def make_device_child(device, sink):
    """Stands in for run_gpu_gates.run_child: same signature and return shape."""
    def run_child(args, mode, forced):
        binary = ROOT / device.build_dir / DRIVER
        corpus = [ROOT / f for f in args.corpus]
        out_dir = ROOT / device.build_dir / ("output_forced" if forced else "output_natural")
        forced = forced or device.forced
        device.shell(f"rm -rf {shlex.quote(device.remote(out_dir))} ; mkdir -p {shlex.quote(device.remote(out_dir))}")
        argv = {"hash": [binary, "hash", out_dir, *corpus], "transfer": [binary, "transfer", *corpus]}.get(
            mode, [binary, "memory", args.repeats, *corpus])
        proc = device.shell(device.launch_command(argv, forced=forced), check=False)
        device.wait_exit(binary)
        sink.append(proc.stdout + proc.stderr)
        payload = None
        for line in proc.stdout.splitlines():
            if line.startswith("WORKER_JSON="):
                payload = json.loads(line[len("WORKER_JSON="):])
        if payload is not None and mode == "hash":
            # Keys back to repo-relative local paths, digests taken on the device.
            files = {}
            for local, remote_key in zip(corpus, payload["files"]):
                entry = payload["files"][remote_key]
                digest = None
                if entry["output"]:
                    digest = device.shell(f"sha256sum {shlex.quote(entry['output'])}").stdout.split()[0]
                files[str(local)] = {"rc": entry["rc"], "sha256": digest}
            payload["files"] = files
        elif payload is not None and mode == "transfer":
            # Keys back to local paths, as run_gpu_gates.judge_transfer looks them up.
            payload["files"] = {str(local): payload["files"][remote_key]
                                for local, remote_key in zip(corpus, payload["files"])}
        device.shell(f"rm -rf {shlex.quote(device.remote(out_dir))}", check=False)
        return proc.returncode, payload, proc.stderr
    return run_child


def gpu_gate_namespace(args):
    return argparse.Namespace(corpus=run_gpu_gates.CORPUS_DEFAULT, repeats=run_gpu_gates.REPEATS_DEFAULT,
                              tolerance_mib=run_gpu_gates.TOLERANCE_MIB_DEFAULT, build_dir=args.build_dir)


def case_bit_exact(device, args, log):
    sink = []
    run_gpu_gates.run_child = make_device_child(device, sink)
    rc = run_gpu_gates.gate_bit_exact(gpu_gate_namespace(args))
    log.write("\n".join(sink))
    return rc


def case_idle_memory(device, args, log):
    sink = []
    run_gpu_gates.run_child = make_device_child(device, sink)
    rc = run_gpu_gates.gate_idle_memory(gpu_gate_namespace(args))
    log.write("\n".join(sink))
    return rc, "\n".join(sink)


def case_transfer_bytes(device, args, log):
    sink = []
    run_gpu_gates.run_child = make_device_child(device, sink)
    namespace = gpu_gate_namespace(args)
    namespace.corpus = list(run_gpu_gates.TRANSFER_ROUTES.values())
    rc = run_gpu_gates.gate_transfer_bytes(namespace)
    log.write("\n".join(sink))
    return rc


# ---------------------------------------------------------------------------
# throughput: run_parallel_bench.py measurement over adb.
# ---------------------------------------------------------------------------

class DeviceSubprocess:
    """Stands in for the subprocess module inside run_parallel_bench: every
    command is a local binary plus local paths, launched on the device."""
    DEVNULL, PIPE = subprocess.DEVNULL, subprocess.PIPE

    def __init__(self, device, sink):
        self.device, self.sink = device, sink

    def _wrap(self, cmd):
        return self.device.adb_cmd("shell", self.device.launch_command(cmd))

    def run(self, cmd, **kwargs):
        proc = subprocess.run(self._wrap(cmd), **kwargs)
        self.device.wait_exit(cmd[0])
        self.sink.append(proc.stderr or "")
        return proc

    def Popen(self, cmd, **kwargs):
        return RecordingProcess(self.device, self.sink, cmd, self._wrap(cmd), kwargs)


class RecordingProcess:
    """The Popen surface gate_sample uses (stderr lines, wait, returncode); stderr is also recorded."""

    def __init__(self, device, sink, local_cmd, device_cmd, kwargs):
        self.device, self.sink, self.binary = device, sink, local_cmd[0]
        self.process = subprocess.Popen(device_cmd, **kwargs)
        self.stderr = self._lines()

    def _lines(self):
        for line in self.process.stderr:
            self.sink.append(line)
            yield line

    def wait(self):
        rc = self.process.wait()
        self.device.wait_exit(self.binary)
        return rc

    @property
    def returncode(self):
        return self.process.returncode


def device_key(device):
    model = device.shell("getprop ro.product.model").stdout.strip()
    soc = device.shell("getprop ro.soc.model").stdout.strip()
    return f"Android-{model}-{soc}".replace(" ", "_")


def case_throughput(device, args, log, mode):
    sink = []
    run_parallel_bench.subprocess = DeviceSubprocess(device, sink)
    build = ROOT / device.build_dir
    workdir = ROOT / "native" / "scripts" / "tmp" / "android_gates" / "throughput_workdir"
    os.makedirs(workdir, exist_ok=True)
    device.shell(f"mkdir -p {shlex.quote(device.remote(workdir))}")
    bench = argparse.Namespace(dng_binary=str(build / "test_concurrent_decode_android"),
                               raw_binary=str(build / "probe_concurrent_raw_android"), workdir=str(workdir))
    try:
        measured = run_parallel_bench.gate_measure(bench, str(ROOT))
    except SystemExit as exc:  # gate_measure exits on a failed decode
        print(exc)
        log.write("".join(sink))
        return 1, "".join(sink)
    finally:
        run_parallel_bench.subprocess = subprocess
    text = "".join(sink)
    log.write(text)
    key = device_key(device)
    data = json.load(open(args.baseline)) if os.path.isfile(args.baseline) else {"hosts": {}}
    entry = data["hosts"].get(key)
    if entry is not None:
        bad = run_parallel_bench.gate_judge(entry, measured)
        print(f"GATE throughput {'FAIL' if bad else 'PASS'} host={key} mode={mode}")
        return (1 if bad else 0), text
    lines = capability_lines(text)
    memory_model = "unified" if lines and "|unified_memory=1|" in lines[0] else "discrete"
    need = run_parallel_bench.GATE_SCALING[("vulkan", memory_model)]
    bad = 0
    for route, by_width in measured.items():
        medians = {w: statistics.median(s) for w, s in by_width.items()}
        ratio = medians[2] / medians[1]
        ok = ratio >= need
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} scaling {route}: medians img/s "
              f"{', '.join(f'w{w}={m:.2f}' for w, m in medians.items())} width2/width1={ratio:.2f} "
              f"need>={need} (vulkan {memory_model})")
    if bad:
        print(f"GATE throughput FAIL host={key} mode={mode}: scaling")
        return 1, text
    print(f"GATE throughput SKIP: no baseline entry for host {key} in {args.baseline} (scaling passed)")
    return SKIP_RC, text


# ---------------------------------------------------------------------------

def case_matrix(device, args, log, mode):
    argv = [sys.executable, str(ROOT / "native/tests/run_decode_matrix.py"), "--repo-root", str(ROOT),
            "--platform", "android", "--adb", device.adb, "--android-serial", device.serial,
            "--android-ndk", args.android_ndk, "--android-remote-dir", f"{REMOTE_ROOT}/matrix",
            "--android-test-decode", f"{args.build_dir}/test_decode_android",
            "--android-ffi-harness", f"{args.build_dir}/dng_ffi_harness_android",
            "--android-device-handoff-harness", f"{args.build_dir}/test_device_handoff_android",
            "--android-include-lossy", "--repeat", "1", "--env", PIPELINE_CACHE]
    if mode == "discrete":
        argv += ["--env", f"{ENV_NAME}=discrete"]
    proc = subprocess.run(argv, cwd=ROOT, capture_output=True, text=True, creationflags=NO_WINDOW)
    log.write(proc.stdout + proc.stderr)
    summary = [l for l in proc.stdout.splitlines() if l.startswith("[MATRIX")]
    print("\n".join(summary[-3:]))
    return proc.returncode, proc.stdout + proc.stderr


def case_device_test(device, case, log):
    binary, arguments = DEVICE_TESTS[case]
    argv = [ROOT / device.build_dir / binary, *(ROOT / a if (ROOT / a).is_file() else a for a in arguments)]
    proc = device.shell(device.launch_command(argv, cwd=REMOTE_ROOT), check=False)
    device.wait_exit(argv[0])
    text = proc.stdout + proc.stderr
    log.write(text)
    executed = [int(n) for n in SUMMARY_RE.findall(proc.stdout)]
    rc = proc.returncode
    # The same pass-line table as the host runner: the Android build shares the host test's source.
    pass_line = run_tests.PASS_LINES.get(binary.removesuffix("_android"))
    if rc == 0 and pass_line is not None:
        if not re.search(pass_line, text, re.MULTILINE):
            print(f"{binary}: exit 0 but the pass line {pass_line!r} is missing (vacuous run)")
            rc = 1
    elif rc == 0 and (not executed or max(executed) == 0):
        print(f"{binary}: exit 0 but no SUMMARY line with executed > 0 (vacuous run)")
        rc = 1
    print("\n".join(l for l in text.splitlines() if "SUMMARY" in l or l.startswith(("VERDICT", "STAGE4_ORIENTED_RESULT")))[-2000:])
    return rc, (text if case in MODE_READING_DEVICE_TESTS else None)


def case_reference(device, args, log):
    """Pulls every output to <log-dir>/reference/<mode>/<build>/<sample>/ and compares them there."""
    local_root = ROOT / args.log_dir / "reference"
    builds = {"current": device.remote(ROOT / args.build_dir), "reference": REFERENCE_REMOTE}
    rc, forced_text = 0, []
    for mode in args.modes:
        for build_name, remote_dir in builds.items():
            for sample in REFERENCE_SAMPLES:
                remote_out = f"{REMOTE_ROOT}/artifacts/reference/{mode}/{build_name}/{sample}"
                forced = f"export {ENV_NAME}=discrete ; " if mode == "discrete" else ""
                proc = device.shell(
                    f"rm -rf {shlex.quote(remote_out)} ; mkdir -p {shlex.quote(remote_out)} ; "
                    f"cd {shlex.quote(remote_dir)} ; export LD_LIBRARY_PATH={shlex.quote(remote_dir)} ; "
                    f"export {PIPELINE_CACHE} ; {forced}./{REFERENCE_HARNESS} {shlex.quote(device.remote(ROOT / sample))}"
                    f" 1 --save-raw {shlex.quote(remote_out)} --repo-root {REMOTE_ROOT}", check=False)
                device.wait_exit(REFERENCE_HARNESS)
                text = proc.stdout + proc.stderr
                local_out = local_root / mode / build_name / sample
                local_out.mkdir(parents=True, exist_ok=True)
                if proc.returncode == 0:
                    subprocess.run(device.adb_cmd("pull", f"{remote_out}/.", str(local_out)), capture_output=True,
                                   check=True, creationflags=NO_WINDOW)
                (local_out / run_tests.REFERENCE_RC_FILE).write_text(str(proc.returncode))
                (local_out / "harness.log").write_text(text)
                log.write(f"DECODE mode={mode} build={build_name} {sample} rc={proc.returncode}\n")
                if mode == "discrete" and build_name == "current":
                    forced_text.append(text)
        mode_rc, report = run_tests.compare_decode_outputs(local_root / mode / "current",
                                                           local_root / mode / "reference")
        log.write(report + "\n")
        print(f"reference mode={mode} rc={mode_rc} {report.splitlines()[-1]}")
        rc = rc or mode_rc
    # Rule 1 on the forced-discrete decodes of this build (None when the discrete mode was not requested).
    return rc, ("\n".join(forced_text) if forced_text else None)


def build(args):
    for target in TARGETS:
        argv = [sys.executable, str(ROOT / "native/scripts/build_native_watchdog.py"), "--platform", "android",
                "--target", target, "--android-ndk", args.android_ndk,
                "--cmake-arg=-DDNG_ENABLE_HEIF=OFF", "--cmake-arg=-DCEYX_ENABLE_JXL=OFF"]
        if target != TARGETS[0]:
            argv.append("--skip-configure")
        rc = subprocess.run(argv, cwd=ROOT, creationflags=NO_WINDOW).returncode
        print(f"BUILD {target} RC={rc}")
        if rc != 0:
            return rc
    return 0


def stage(device, args):
    device.shell(f"rm -rf {REMOTE_ROOT} ; mkdir -p {REMOTE_ROOT}")
    build_dir = ROOT / args.build_dir
    libcxx = run_decode_matrix._libcxx_path(Path(args.android_ndk), "arm64-v8a")
    # The matrix stages its own binaries and samples under REMOTE_ROOT/matrix.
    reference = "reference" in args.cases
    executables = [*OWN_BINARIES, *([REFERENCE_HARNESS] if reference else [])]
    files = [build_dir / t for t in executables] + sorted(build_dir.glob("*.so"))
    samples = sorted({ROOT / f for f in run_gpu_gates.CORPUS_DEFAULT}
                     | {ROOT / f for r in run_parallel_bench.GATE_ROUTES.values() for f in r["files"]}
                     | {ROOT / f for f in DEVICE_TEST_SAMPLES}
                     | ({ROOT / f for f in REFERENCE_SAMPLES} if reference else set()))
    reference_files = ([args.reference_build_dir / REFERENCE_HARNESS, args.reference_build_dir / "libdng_decoder_native.so"]
                       if reference else [])
    missing = ([str(f) for f in files + samples + reference_files if not f.is_file()]
               + ([] if libcxx else ["libc++_shared.so"]))
    if missing:
        raise RuntimeError(f"missing input {missing}")
    for path in files + samples:
        device.push(path)
    for local, remote in ([(libcxx, f"{device.remote(build_dir)}/libc++_shared.so")]
                          + [(f, f"{REFERENCE_REMOTE}/{f.name}") for f in reference_files]
                          + ([(libcxx, f"{REFERENCE_REMOTE}/libc++_shared.so")] if reference else [])):
        device.shell(f"mkdir -p {shlex.quote(os.path.dirname(remote))}")
        subprocess.run(device.adb_cmd("push", str(local), remote),
                       capture_output=True, check=True, creationflags=NO_WINDOW)
    device.shell(f"chmod 755 {' '.join(shlex.quote(device.remote(build_dir / t)) for t in executables)}"
                 + (f" {REFERENCE_REMOTE}/{REFERENCE_HARNESS}" if reference else ""))


def resolve_ndk(requested):
    if requested:
        return requested
    found = run_decode_matrix._select_ndk_candidate(run_decode_matrix._candidate_ndk_roots())
    return str(found) if found else ""


def main(argv=None, announce=print):
    """announce(text) is called exactly once, with the setup result (or why it did not happen)."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", default=os.environ.get("ADB_SERIAL"))
    ap.add_argument("--adb", default=run_decode_matrix.shutil.which("adb") or "")
    ap.add_argument("--android-ndk", default=os.environ.get("ANDROID_NDK_HOME"))
    ap.add_argument("--build-dir", default=BUILD_DIR_DEFAULT, help="repo-relative Android build dir")
    ap.add_argument("--build", action="store_true", help="build every needed Android target first")
    ap.add_argument("--modes", nargs="+", choices=MODES, default=list(MODES))
    ap.add_argument("--cases", nargs="+", choices=CASES, default=list(DEFAULT_CASES))
    ap.add_argument("--reference-build-dir", type=Path,
                    help="the reference checkout's Android build dir; adds the reference case")
    ap.add_argument("--baseline", default=str(ROOT / "native/tests/data/throughput_baseline.json"))
    ap.add_argument("--log-dir", default="native/scripts/tmp/android_gates/logs", help="repo-relative")
    ap.add_argument("--keep", action="store_true", help="leave the device directory in place")
    args = ap.parse_args(argv)
    if args.reference_build_dir is not None:
        args.reference_build_dir = (ROOT / args.reference_build_dir).resolve()
        if "reference" not in args.cases:
            args.cases.append("reference")
    elif "reference" in args.cases:
        ap.error("the reference case needs --reference-build-dir")

    serials = authorized_serials(args.adb)
    if args.serial:
        serials = [s for s in serials if s == args.serial]
    if not serials and not args.serial:
        announce(f"GATE android-device SKIP: no authorized adb device{'' if args.adb else ' (adb not on PATH)'}")
        return SKIP_RC
    if len(serials) != 1:
        # More than one phone without --serial, or the requested serial is
        # absent: a gate the caller expects to run must not turn into a skip.
        announce(f"GATE android-device FAIL: need exactly one authorized adb device"
                 f"{f' with serial {args.serial}' if args.serial else ' (pass --serial)'}, found {serials or 'none'}")
        return 1
    args.android_ndk = resolve_ndk(args.android_ndk)
    if not args.android_ndk:
        announce("GATE android-device FAIL: no Android NDK (--android-ndk / ANDROID_NDK_HOME)")
        return 1
    if args.build and build(args) != 0:
        announce("GATE android-device FAIL: Android build failed")
        return 1
    device = Device(args.adb, serials[0], args.build_dir)
    log_dir = ROOT / args.log_dir
    os.makedirs(log_dir, exist_ok=True)
    stage(device, args)
    announce(f"device={serials[0]} ndk={args.android_ndk} build={args.build_dir} staged={REMOTE_ROOT}")

    results = []
    try:
        for case in args.cases:
            modes = (["both"] if case in BOTH_MODE_CASES
                     else ["default"] if case in DEVICE_TESTS and case not in MODE_READING_DEVICE_TESTS
                     else args.modes)
            for mode in modes:
                device.forced = mode == "discrete"
                log_path = log_dir / f"{case}_{mode}.log"
                print(f"=== CASE {case} mode={mode}", flush=True)
                with open(log_path, "w") as log:
                    if case == "bit-exact":
                        rc, text = case_bit_exact(device, args, log), None
                    elif case == "transfer-bytes":
                        rc, text = case_transfer_bytes(device, args, log), None
                    elif case in DEVICE_TESTS:
                        rc, text = case_device_test(device, case, log)
                    elif case == "idle-memory":
                        rc, text = case_idle_memory(device, args, log)
                    elif case == "throughput":
                        rc, text = case_throughput(device, args, log, mode)
                    elif case == "reference":
                        rc, text = case_reference(device, args, log)
                    else:
                        rc, text = case_matrix(device, args, log, mode)
                if text is not None:
                    ok, detail = mode_exercised(text, "discrete" if mode == "both" else mode)
                    print(f"capability {'ok' if ok else 'FAIL'}: {detail}")
                    if not ok:
                        rc = 1
                print(f"CASE {case} mode={mode} RC={rc} log={log_path.relative_to(ROOT)}", flush=True)
                results.append(rc)
    finally:
        device.forced = False
        if not args.keep:
            device.shell(f"rm -rf {REMOTE_ROOT}", check=False)
    if all(rc == 0 for rc in results):
        return 0
    return SKIP_RC if all(rc in (0, SKIP_RC) for rc in results) else 1


if __name__ == "__main__":
    sys.exit(main())
