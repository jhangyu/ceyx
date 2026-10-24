#!/usr/bin/env python3
"""Library-level GPU gates on an attached Android device (the Vulkan host).

Runs on the development host, drives the phone over adb. Every case runs in the
default mode and in the forced-discrete mode (CEYX_GPU_MEMORY_MODEL=discrete,
read by native/src/pipeline/gpu_capability.cpp) and prints its own line:
    CASE <case> mode=<mode> RC=<rc> seconds=<s> log=<path>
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
  kernels, stage4-oriented, stage4-yuv420
               the Android builds of ceyx_kernel_tests, test_stage4_oriented
               and test_stage4_yuv420_output, run on the device. stage4-yuv420
               runs in each mode; kernels and stage4-oriented never select a GPU
               device, cannot see the override, and run in the default mode only.
               Exit 0 plus the host runner's pass line (or a "[<X> SUMMARY]
               executed=<n>" line with n > 0) passes.

Setup, done once per run: the adb serial (--serial; otherwise the first
authorized device in `adb devices` order), a check that the prebuilt Android
build of every target is current (a missing or stale build FAILS and names
BUILD_COMMAND; the run never builds), and one push of every binary and sample.
`--build` builds every target and exits; it runs no case.

Pre-registered rule added by this runner (each gate's own rules stay in its
script and are reused unchanged): a matrix, idle-memory or stage4-yuv420 case
FAILS unless its device output holds a capability line ("gpu|ev=capability|")
with api=vulkan, and in the discrete mode also override=discrete and
unified_memory=0: otherwise the mode under test was not exercised.

Device directory: /data/local/tmp/ceyx-gates (removed at the end unless --keep;
every run pushes everything again, so nothing has to stay on the device).
"""
import argparse
import json
import os
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "native" / "tests"))
import run_decode_matrix  # noqa: E402
import run_gpu_gates  # noqa: E402
import run_tests  # noqa: E402

SKIP_RC = 77
REMOTE_ROOT = "/data/local/tmp/ceyx-gates"
ENV_NAME = "CEYX_GPU_MEMORY_MODEL"
# Vulkan pipeline cache file, one per run (REMOTE_ROOT is removed at the end): every device process reuses it.
PIPELINE_CACHE = f"DNG_VK_PIPELINE_CACHE_PATH={REMOTE_ROOT}/vk_pipeline_cache.bin"
CAPABILITY_MARK = "gpu|ev=capability|"
MODES = ("default", "discrete")
BUILD_DIR_DEFAULT = "native/build-android/android-arm64"
BUILD_COMMAND = "python3 native/scripts/android_device_gates.py --build"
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
CASES = ("matrix", "bit-exact", "idle-memory", "transfer-bytes", *DEVICE_TESTS)
BOTH_MODE_CASES = ("bit-exact", "idle-memory", "transfer-bytes")  # the gate runs both modes itself
TARGETS = ("dng_decoder_native", "test_decode_android", "dng_ffi_harness_android",
           "test_device_handoff_android", DRIVER, *(binary for binary, _args in DEVICE_TESTS.values()))
OWN_BINARIES = (DRIVER, *(binary for binary, _args in DEVICE_TESTS.values()))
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
        from cwd (default: the device build directory). The trailing `exit $?`
        makes the remote shell reap the binary before adb shell returns, so the
        GPU device teardown of one launch never overlaps the next."""
        forced = self.forced if forced is None else forced
        lib_dir = self.remote(self.build_dir)
        mapped = [self.remote(a) if os.path.isabs(str(a)) and Path(os.path.abspath(a)).is_relative_to(ROOT)
                  else str(a) for a in argv]
        env = f"export {PIPELINE_CACHE} ; " + (f"export {ENV_NAME}=discrete ; " if forced else "")
        return (f"cd {shlex.quote(cwd or lib_dir)} ; export LD_LIBRARY_PATH={shlex.quote(lib_dir)} ; {env}"
                + " ".join(shlex.quote(m) for m in mapped) + " ; exit $?")


def authorized_serials(adb):
    """Authorized devices in `adb devices` order; [] without adb. A failing
    `adb devices` raises (it is not "no device")."""
    if not adb:
        return []
    serials, _raw = run_decode_matrix._parse_attached_devices(adb)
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


def build_is_current(build_dir):
    """(current, detail): a dry run of the build of every target does no work.
    The dry run executes nothing, so it cannot change the build dir."""
    root = ROOT / build_dir
    cache = root / "CMakeCache.txt"
    if not cache.is_file():
        return False, f"no Android build in {build_dir}"
    found = re.search(r"^CMAKE_GENERATOR:INTERNAL=(.*)$", cache.read_text(encoding="utf-8"), re.MULTILINE)
    generator = found.group(1).strip() if found else ""
    if generator not in ("Ninja", "Unix Makefiles"):
        return False, f"cannot dry-run generator {generator!r} of {build_dir}"
    proc = subprocess.run(["cmake", "--build", str(root), "--target", *TARGETS, "--", "-n"], capture_output=True,
                          text=True, errors="replace", creationflags=NO_WINDOW)
    if proc.returncode != 0:
        return False, f"dry run of {build_dir} failed rc={proc.returncode}: {(proc.stdout + proc.stderr)[-500:]}"
    if generator == "Ninja":
        stale = "ninja: no work to do." not in proc.stdout
    else:
        stale = re.search(r"Building |Linking ", proc.stdout) is not None
    return (not stale), (f"{build_dir} is current" if not stale else f"{build_dir} is stale (sources changed)")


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
    files = [build_dir / t for t in OWN_BINARIES] + sorted(build_dir.glob("*.so"))
    samples = sorted({ROOT / f for f in run_gpu_gates.CORPUS_DEFAULT} | {ROOT / f for f in DEVICE_TEST_SAMPLES})
    missing = [str(f) for f in files + samples if not f.is_file()] + ([] if libcxx else ["libc++_shared.so"])
    if missing:
        raise RuntimeError(f"missing input {missing}")
    for path in files + samples:
        device.push(path)
    subprocess.run(device.adb_cmd("push", str(libcxx), f"{device.remote(build_dir)}/libc++_shared.so"),
                   capture_output=True, check=True, creationflags=NO_WINDOW)
    device.shell(f"chmod 755 {' '.join(shlex.quote(device.remote(build_dir / t)) for t in OWN_BINARIES)}")


def resolve_ndk(requested):
    if requested:
        return requested
    found = run_decode_matrix._select_ndk_candidate(run_decode_matrix._candidate_ndk_roots())
    return str(found) if found else ""


def announce_setup(text):
    print(f"SETUP {text}", flush=True)


def main(argv=None, announce=announce_setup):
    """announce(text) is called exactly once, with the setup result (or why it did not happen);
    run_tests.py reads the `SETUP <text>` line as the phone group's setup line."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", default=os.environ.get("ADB_SERIAL"))
    ap.add_argument("--adb", default=run_decode_matrix.shutil.which("adb") or "")
    ap.add_argument("--android-ndk", default=os.environ.get("ANDROID_NDK_HOME"))
    ap.add_argument("--build-dir", default=BUILD_DIR_DEFAULT, help="repo-relative Android build dir")
    ap.add_argument("--build", action="store_true", help="build every needed Android target, then exit")
    ap.add_argument("--modes", nargs="+", choices=MODES, default=list(MODES))
    ap.add_argument("--cases", nargs="+", choices=CASES, default=list(CASES))
    ap.add_argument("--log-dir", default="native/scripts/tmp/android_gates/logs", help="repo-relative")
    ap.add_argument("--keep", action="store_true", help="leave the device directory in place")
    args = ap.parse_args(argv)

    args.android_ndk = resolve_ndk(args.android_ndk)
    if args.build:
        if not args.android_ndk:
            print("GATE android-device FAIL: no Android NDK (--android-ndk / ANDROID_NDK_HOME)")
            return 1
        return build(args)

    try:
        serials = authorized_serials(args.adb)
    except (RuntimeError, OSError) as exc:
        announce(f"GATE android-device FAIL: adb devices failed: {exc}")
        return 1
    if not serials and not args.serial:
        announce(f"GATE android-device SKIP: no authorized adb device{'' if args.adb else ' (adb not on PATH)'}")
        return SKIP_RC
    if args.serial and args.serial not in serials:
        # The requested serial is absent: a gate the caller expects to run must not turn into a skip.
        announce(f"GATE android-device FAIL: no authorized adb device with serial {args.serial}, found {serials or 'none'}")
        return 1
    serial = args.serial or serials[0]
    if not args.android_ndk:
        announce("GATE android-device FAIL: no Android NDK (--android-ndk / ANDROID_NDK_HOME)")
        return 1
    current, detail = build_is_current(args.build_dir)
    if not current:
        announce(f"GATE android-device FAIL: {detail}; build it with: {BUILD_COMMAND}")
        return 1
    device = Device(args.adb, serial, args.build_dir)
    log_dir = ROOT / args.log_dir
    os.makedirs(log_dir, exist_ok=True)
    stage(device, args)
    announce(f"device={serial} (first of {serials}) ndk={args.android_ndk} build={args.build_dir} current "
             f"staged={REMOTE_ROOT}")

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
                started = time.monotonic()
                with open(log_path, "w") as log:
                    if case == "bit-exact":
                        rc, text = case_bit_exact(device, args, log), None
                    elif case == "transfer-bytes":
                        rc, text = case_transfer_bytes(device, args, log), None
                    elif case in DEVICE_TESTS:
                        rc, text = case_device_test(device, case, log)
                    elif case == "idle-memory":
                        rc, text = case_idle_memory(device, args, log)
                    else:
                        rc, text = case_matrix(device, args, log, mode)
                if text is not None:
                    ok, detail = mode_exercised(text, "discrete" if mode == "both" else mode)
                    print(f"capability {'ok' if ok else 'FAIL'}: {detail}")
                    if not ok:
                        rc = 1
                print(f"CASE {case} mode={mode} RC={rc} seconds={time.monotonic() - started:.1f} "
                      f"log={log_path.relative_to(ROOT)}", flush=True)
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
