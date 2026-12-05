#!/usr/bin/env python3
"""Every kept native test, run in groups that share one setup.

  python3 native/tests/run_tests.py [--group G ...] [--build-dir native/build]
                                    [--adb-serial SERIAL] [--python PYTHON]

Groups (default: every group). Each group prints its `[GROUP <name>] setup ...`
line exactly once, then one `[CASE <group>:<case>]` line per case:
  host         corpus manifest verified once; pure CPU test binaries
  library      the decoder library built and loadable; tests that link it
               without decoding on the GPU
  gpu-decode   decode fixtures verified once; the decode matrix (with its FFI,
               hand-off, colour, oriented and encode harness cases) and
               the GPU decode test binaries, serial on one GPU
  memory       one fresh process per case (the process is the measured object):
               reclaim tests, the GPU gates, colour identity
  phone        the first authorized adb device (or --adb-serial), the prebuilt
               Android build (android_device_gates.py; a missing or stale build
               fails and names its build command), a push of only the files
               that differ from the device's persistent staging directory
  dart-hermetic, dart-dylib
               the Ceyx plugin's Dart tests (flutter_groups.py)
  tooling      the build/CI tooling's Python tests (run_python_tests.py) and
               the repo-static guards (ci.py guards)

The groups run in LANES, concurrently; the groups of one lane run in order:
  CPU lane    host, dart-hermetic, tooling
  GPU lane    library, gpu-decode, memory, dart-dylib (every process that
              decodes on this host's GPU, so no two of them share it)
  phone lane  phone (the device is separate hardware)
The two Dart groups never run at the same time (one Flutter package).

Before any group: every package of native/tests/requirements.txt must import in
--python (else the run fails naming the module and the install command), and no
test directory may hold a fixed-delay wait (DELAY_PATTERN; the one recorded
exception is DELAY_EXCEPTIONS).

Limits (non-zero exit when exceeded): the whole run TOTAL_BUDGET_SECONDS of
wall time; each case CASE_LIMIT_SECONDS unless CASE_LIMITS records a larger
limit and why its shared setup makes it one case. Every Dart test is a case.
The slowest SLOWEST_SHOWN cases are always listed. Each check a test binary
times with `[CHECK TIME]` lines (test_report.h) is also limited to
CASE_LIMIT_SECONDS; a check run repeatedly may reach REPEATED_CHECK_MAX_SECONDS
when its median stays under the limit. Offenders are `[TESTS CHECK OVER LIMIT]`
lines and count in over_limit.

From the command line, every line printed is also written to <artifact-dir>/run_tests.log: one
`[CASE ...]` line per case with its rc, duration and command, one
`[GROUP ...] done` line per group with its duration, then the summary.

Case verdict, from the case's own exit code: 0 = pass; 77 = declared skip
(the reason line is printed and listed); anything else = fail. A test binary
that exits 0 must also print a `[<X> SUMMARY] executed=<n>` line with n > 0,
or, for a binary without that line, its own final pass line (PASS_LINES).
A missing binary fails its case. Summary line, then (command line only) the run's exit code and wall time:
  [TESTS SUMMARY] executed=<n> skipped=<m> failed=<k> over_limit=<j>
  [TESTS RUN] rc=<rc> <seconds>s budget=<TOTAL_BUDGET_SECONDS>s
skipped counts every declared skip at any level (group, case, sub-case, Dart
test), each listed as a `[TESTS SKIP]` line.
Exit: 1 if a preflight, a case, a setup or a limit failed, else 77 if nothing
ran but a declared skip, else 0.

Callers that need to quarantine a known host failure (prepush) pass a
`judge(item, rc, text, log) -> 0|1` through GroupContext; the item of a case
is `<group>:<case>`.
"""
import argparse
import ctypes
import dataclasses
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import threading
import time
import traceback
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Optional

REPO = Path(__file__).resolve().parents[2]
TESTS = REPO / "native" / "tests"
SCRIPTS = REPO / "native" / "scripts"
SKIP_RC = 77
MANIFEST = "native/tests/raw_corpus_manifest.json"
LOSSLESS = "image_samples/lossless_dng_sample.dng"
LOSSY = "image_samples/lossy_dng_sample.dng"
RAW_SAMPLE = "image_samples/raw_sample.arw"
XTRANS_SAMPLE = "image_samples/raw_corpus/fuji_xt3.raf"
LINEAR_RGB_SAMPLE = "image_samples/raw_corpus/sigma_sd_quattro_h_19.x3f"
# One per check, printed by test_report.h: "[CHECK TIME] <Prefix> <name> seconds=<s>".
CHECK_TIME_RE = re.compile(r"^\[CHECK TIME\] (.+) seconds=([0-9.]+)$", re.MULTILINE)
# A check over CASE_LIMIT_SECONDS passes only when it ran at least twice, its
# median is under CASE_LIMIT_SECONDS and its max is within this (user ruling 2026-10-25).
REPEATED_CHECK_MAX_SECONDS = 3.0
# Checks allowed over CASE_LIMIT_SECONDS: "<Prefix> <name>" as printed on the
# [CHECK TIME] line -> (max seconds, why). Each is a recorded user ruling, not a
# general raise.
CHECK_LIMITS = {
    "IdleFunnel F7_idle_slot_free_returns_process_memory":
        (3.0, "user ruling 2026-10-25: re-reads process memory until the OS finishes the asynchronous GPU memory release (macOS and Mali drivers, 1-2 s)"),
    "IdleFunnel F12_first_decode_memory_returned_after_idle":
        (3.0, "user ruling 2026-10-25: same asynchronous GPU memory release wait as F7"),
    "IdleFunnel F11_decode_memory_returned_after_idle":
        (3.0, "user ruling 2026-10-25: same asynchronous GPU memory release wait as F7"),
    "IdleFunnel F10_cold_pages_handoff":
        (3.0, "user ruling 2026-10-25 (R2-ext): idle step 5 waits for the OS to page 256 MiB of live memory out "
              "(0.6 s Mali and Adreno phones), not our code; the rest of the check is about 0.3-0.45 s"),
    "IdleFunnel G5_cold_page_reaccess_cost":
        (3.0, "user ruling 2026-10-25 (R2-ext): the OS pages 256 MiB out at idle step 5 (0.7-1.0 s) and back in on "
              "re-access (0.4 s; the check holds that part to 600 ms), not our code; the rest is about 0.25 s"),
    "GpuGates worker memory idle shrink":
        (3.0, "user ruling 2026-10-25 (R2-ext): waits for the Mali driver to return the freed GPU pages (about 0.85 s), not our code"),
}
SUMMARY_RE = re.compile(r"^\[([^\]]+) SUMMARY\] executed=(\d+) skipped=(\d+)", re.MULTILINE)
# Test binaries that print no SUMMARY line: the final line each prints only
# after every check of the run passed (proves the exit 0 is not a vacuous run).
PASS_LINES = {
    "test_abi_layout": r"^ABI_LAYOUT_OK$",
    "test_codec_roundtrip": r"^CODEC_ROUNDTRIP_OK$",
    "test_codec_heif": r"^CODEC_HEIF_OK$",
    "test_heif_color": r"^\[HEIF COLOR\] .* \[PASS\]$",
    "test_slot_config": r"^\[slotcfg\] ALL PASS$",
    "test_yuv420_to_rgba": r"^---- cases=[1-9]\d* failures=0$",
    "test_stage4_yuv420_output": r"^=== SUMMARY pass=[1-9]\d* fail=0 ",
    "test_stage4_oriented": r"^STAGE4_ORIENTED_RESULT: PASS$",  # run on the host by the decode matrix
}
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
HOST_SYSTEM = platform.system()

# Budget of the whole default run. Above the 40 s default because the suite
# decodes full-resolution real RAW files on the GPU; declared in the project
# CLAUDE.md "Project Rules" (user-approved 2026-10-24).
TOTAL_BUDGET_SECONDS = 90.0
CASE_LIMIT_SECONDS = 1.0
SLOWEST_SHOWN = 10
# Cases allowed over CASE_LIMIT_SECONDS: case -> (limit seconds, why one case).
# Each is one process whose setup (GPU device, library, corpus load) is paid
# once and shared by every check inside it; a full-resolution decode is one
# check. Phone cases are named <case>/<mode>. Limits sit about 25% above the
# times measured on an M3 Ultra after the 2026-10-24 test cleanup; phone limits
# about 25% above the slower of a cold (empty Vulkan pipeline cache, right after
# android_device_gates.py --clean-device) and a warm run on the vivo V2507A.
CASE_LIMITS = {
    "gpu-decode:ceyx_decode_tests": (26.0, "six decode test sources in one process: 5-7 corpus files each, "
                                           "one full-resolution decode per check"),
    "gpu-decode:decode-matrix": (17.0, "14 sub-cases, one process per sub-case: one full decode + compare each"),
    "gpu-decode:test_stage4_yuv420_output": (7.0, "30+ checks on one GPU device, 0.2-0.6 s each"),
    "memory:gpu-gates": (5.0, "one process per memory mode (forced discrete on Windows and Linux only, "
                              "ruling R14) x the gates over the decode corpus"),
    "memory:test_concurrent_raw_decode_wrapped": (3.5, "4 lanes x 2 files x 2 phases of concurrent RAW decodes"),
    "library:test_raw_render_params": (2.5, "one Adobe SDK DNG parse + decode shared by every colour check"),
    "memory:test_idle_funnel": (5.0, "two real decodes; F12 and F11 each wait up to 3 s (user ruling 2026-10-25, "
                                     "option b) while the GPU driver returns freed memory, ~1.6 s each on macOS"),
    "memory:colour-identity": (2.0, "two processes decoding the same files serially and in parallel"),
    "tooling:python-tests": (4.0, "one interpreter: ci selftest + ~270 pytest tests (slowest 0.23 s) + manifest"),
    "tooling:ci-guards": (4.0, "twelve repo-static guards over the whole tree in one process"),
    "phone:matrix/default": (24.0, "the decode matrix on the device: 6 sub-cases, each a full decode + compare"),
    "phone:idle-memory/default": (8.0, "one driver process measuring device memory after the corpus decodes"),
    "phone:transfer-bytes/default": (11.0, "one driver process counting transfer bytes over the routes"),
    "phone:stage4-oriented/default": (3.0, "one process: a downscaled Stage1-3 decode once, then 32 orientation checks"),
    "phone:idle-funnel/default": (5.5, "one process: two real decodes plus two 256 MiB cold-page hand-offs "
                                       "(~0.6 s each); device wall time 3.4-4.3 s on both phones"),
    "phone:kernels/default": (2.0, "one process: four kernel test sources on the device"),
    "phone:stage4-yuv420/default": (55.0, "one process: 27 checks on one GPU device; a cold Vulkan pipeline "
                                          "cache compiles every pipeline on the CPU (~44 s cold, ~24 s warm)"),
}

REQUIREMENTS = "native/tests/requirements.txt"
INSTALL_COMMAND = f"python3 -m pip install -r {REQUIREMENTS}"
# requirements.txt project name (lower case) -> the module it installs.
REQUIREMENT_MODULES = {"pytest": "pytest", "pillow": "PIL", "numpy": "numpy"}

# Every tracked test directory.
TEST_DIRS = ("native/tests", "native/scripts/tests", "native/scripts/deps/tests", "native/scripts/ci/tests",
             "plugin/test")
SOURCE_SUFFIXES = (".py", ".c", ".cc", ".cpp", ".h", ".hpp", ".mm", ".m", ".dart", ".cmake", ".sh", ".txt")
# A fixed-delay wait: the word (spelled in two parts so this file does not
# match itself), a non-zero Dart delayed future, or a non-zero Dart timer.
DELAY_PATTERN = re.compile(
    "sl" "eep"
    r"|Future(<\w+>)?\.delayed\((const )?Duration\(\w+: *[1-9]"
    r"|Timer(\.periodic)?\((const )?Duration\(\w+: *[1-9]",
    re.IGNORECASE)
# (repo-relative file, stripped line) -> the ruling that keeps it.
DELAY_EXCEPTIONS = {
    ("native/tests/test_concurrent_raw_decode_wrapped.cpp",
     "std::this_thread::" "sl" "eep_for(std::chrono::milliseconds(50));"):
        "user ruling R5 2026-10-24: the settle window before re-hashing a returned frame stays",
    ("native/tests/gpu_gate_device_driver.cpp", "us" "l" "eep(kIdleReadIntervalMs * 1000);"):
        "user ruling R11 2026-10-24: the settle wait for driver-delayed GPU frees (Mali) stays",
    ("native/tests/test_memory_instrument.h",
     "std::this_thread::" "sl" "eep_for(std::min<Clock::duration>(interval, kReturnObservationCap - "
     "(Clock::now() - start)));"):
        "user ruling 2026-10-25, option b: the one helper that re-reads process memory at doubling "
        "intervals (3 s cap) while the macOS and Mali GPU drivers finish returning freed memory",
}


def strict_judge(item: str, rc: int, text: str, log: Path) -> int:
    return 1 if rc else 0


# The allocator setting the shipped apps start with (app/macos/Runner/Info.plist LSEnvironment,
# user ruling G4, INVARIANTS.md): macOS 27 xzone malloc otherwise keeps freed blocks >= 128 KiB
# and the idle funnel cannot return them. Set for every child on every platform; other
# allocators ignore the name. GroupContext applies it, so every caller (this CLI, ci.py
# prepush) runs the children with it.
PRODUCTION_ALLOCATOR_ENV = {"MallocLargeCache": "0"}


@dataclass
class GroupContext:
    repo_root: Path
    build_dir: Path  # absolute
    artifact_dir: Path  # scratch for logs, dumps and reports
    env: dict
    python: str  # interpreter for Python children (needs native/tests/requirements.txt)
    adb_serial: Optional[str] = None
    emit: Callable = field(default=lambda line: print(line, flush=True))
    judge: Callable = strict_judge
    inner_skips: list = field(default_factory=list)  # (where, name)
    timings: list = field(default_factory=list)  # (item, seconds) of every case
    check_times: list = field(default_factory=list)  # (item, check name, seconds) of every timed check
    dist_equivalence_args: list = field(default_factory=list)  # library group: run_dist_equivalence.py argv
    last_command: str = ""  # the argv of the latest run(), for the case line

    def __post_init__(self):
        self.env = {**self.env, **PRODUCTION_ALLOCATOR_ENV}

    def binary(self, name: str) -> Path:
        return self.build_dir / (name + (".exe" if os.name == "nt" else ""))

    def library(self) -> Path:
        name = {"Darwin": "libdng_decoder_native.dylib", "Windows": "dng_decoder_native.dll"}
        return self.build_dir / name.get(HOST_SYSTEM, "libdng_decoder_native.so")

    def run(self, argv, env: Optional[dict] = None) -> tuple:
        """(rc, combined stdout + stderr) of one child, run from the repo root."""
        self.last_command = " ".join(str(a) for a in argv)
        try:
            proc = subprocess.run([str(a) for a in argv], cwd=self.repo_root, env={**self.env, **(env or {})},
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                  errors="replace", creationflags=NO_WINDOW)
        except OSError as exc:
            return 127, f"cannot start {argv[0]}: {exc}"
        return proc.returncode, proc.stdout


@dataclass
class Case:
    name: str
    run: Callable  # (ctx) -> (rc, text)
    binary: bool = False  # a test binary: rc 0 needs a non-vacuous SUMMARY line


@dataclass
class Group:
    name: str
    setup: Callable  # (ctx) -> (rc, description); rc 77 = whole group declared skip
    cases: Callable = lambda ctx: []  # (ctx) -> [Case]
    whole: Optional[Callable] = None  # (ctx) -> (executed, skipped, failed); prints its own setup line


# ---------------------------------------------------------------------------
# Case builders.
# ---------------------------------------------------------------------------
def binary_case(name: str, *args, binary: Optional[str] = None) -> Case:
    """One test executable; args are repo-relative paths or plain strings,
    callables get the context."""
    def run(ctx):
        exe = ctx.binary(binary or name)
        if not exe.is_file():
            return 1, f"FAIL: binary not found: {exe}"
        return ctx.run([exe, *(a(ctx) if callable(a) else a for a in args)])
    return Case(name, run, binary=True)


def merged_case(binary: str, cases: dict) -> Case:
    """A multi-case executable (test_case_driver.h): `--case <name> <argv>...` per case."""
    def run(ctx):
        exe = ctx.binary(binary)
        if not exe.is_file():
            return 1, f"FAIL: binary not found: {exe}"
        argv = [exe]
        for case, args in cases.items():
            argv += ["--case", case, *(a(ctx) if callable(a) else a for a in args)]
        rc, text = ctx.run(argv)
        reported = {m.group(1) for m in SUMMARY_RE.finditer(text)}
        missing = sorted(set(cases) - reported)
        if rc == 0 and missing:
            return 1, text + f"\nFAIL: no SUMMARY line for case(s) {missing}"
        return rc, text
    return Case(binary, run, binary=True)


def script_case(name: str, script: str, *args, python: bool = True) -> Case:
    def run(ctx):
        argv = [ctx.python, REPO / script] if python else [REPO / script]
        return ctx.run([*argv, *(a(ctx) if callable(a) else a for a in args)])
    return Case(name, run)


def out_dir(name: str) -> Callable:
    def resolve(ctx):
        path = ctx.artifact_dir / name
        path.mkdir(parents=True, exist_ok=True)
        return path
    return resolve


def built(name: str) -> Callable:
    return lambda ctx: ctx.binary(name)


# ---------------------------------------------------------------------------
# host
# ---------------------------------------------------------------------------
def prepare_corpus(ctx) -> bool:
    """Writes the derived corpus fixtures that are absent, then verifies the manifest hashes.

    Once per run, before the lanes start: host (CPU lane) and gpu-decode (GPU lane) both read the
    fixtures and run concurrently, so generating them inside either group would race the other."""
    rc, text = ctx.run([ctx.python, TESTS / "verify_raw_corpus.py", "--manifest", MANIFEST])
    last = text.strip().splitlines()[-1] if text.strip() else ""
    ctx.emit(f"[TESTS CORPUS] {'ready' if rc == 0 else 'FAILED'}: {MANIFEST}: {last}")
    if rc != 0:
        ctx.emit(text)
    return rc == 0


def setup_host(ctx):
    return 0, "corpus manifest verified before the lanes started"


def host_cases(ctx):
    return [
        binary_case("test_raw_layout_contract"),
        binary_case("test_raw_file_router"),
        binary_case("test_raw_auto_exposure"),
        binary_case("test_libraw_frontend", "--manifest", MANIFEST),
    ]


# ---------------------------------------------------------------------------
# library
# ---------------------------------------------------------------------------
RETIRED_SYMBOLS = (
    # Deleted with the RGBA/RGB8 output pool: any one reappearing means the pool came back.
    "dng_decode_and_process", "dng_decode_and_process_sized", "dng_free_rgba_buffer",
    "dng_rgba_output_acquire", "dng_rgba_output_release", "dng_rgba_output_checked_out_count",
    "dng_debug_pool_checked_out", "raw_decode_and_process",
    # The retired HEIF C ABI wrapper and the explicit pipeline-cache save entry.
    "heif_probe", "heif_decode_rgba", "heif_release", "heif_error_name", "dng_decoder_save_pipeline_cache",
)
# Must stay exported: proves an absence above is real, not an unreadable dump.
PRESENT_SYMBOLS = ("ceyx_decode_into_buffer", "ceyx_probe_output_size", "dng_free_result")
# The export listing tool per host (same parsed shape, see assert_exports.parse_dump).
EXPORT_DUMPERS = {"Darwin": (["nm", "-gU"], "macos"), "Linux": (["nm", "-D", "--defined-only"], "linux"),
                  "Windows": (["dumpbin", "-exports"], "windows")}


def load_decoder_library(ctx):
    """Loads the decoder library into the runner. Its first load of a freshly written
    file pays the OS one-time security scan of the library and its dependency dylibs;
    loading it in group setup keeps that cost out of every timed check.
    Returns (rc, text); text names the library on failure."""
    lib = ctx.library()
    if not lib.is_file():
        return 1, f"decoder library not built: {lib}"
    try:
        ctypes.CDLL(str(lib))
    except OSError as exc:
        return 1, f"decoder library does not load: {lib}: {exc}"
    return 0, f"library={lib} loads"


def setup_library(ctx):
    lib = ctx.library()
    rc, text = load_decoder_library(ctx)
    if rc != 0:
        return rc, text
    uuid = "-"
    if shutil.which("dwarfdump"):
        _rc, text = ctx.run(["dwarfdump", "--uuid", lib])
        uuid = " ".join(re.findall(r"UUID: (\S+)", text)) or "-"
    return 0, f"library={lib} loads uuid={uuid}"


def retired_symbols(ctx):
    """The dump is captured whole, then parsed (never piped into grep, where
    SIGPIPE on a match inverts the verdict)."""
    sys.path.insert(0, str(SCRIPTS))
    import assert_exports
    dumper, dump_platform = EXPORT_DUMPERS[HOST_SYSTEM]
    if HOST_SYSTEM == "Windows" and shutil.which(dumper[0]) is None:
        # dumpbin lives in the Visual Studio toolchain, which a plain shell (ssh, Explorer) does not put on PATH.
        vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
        rc, found = ctx.run([vswhere, "-latest", "-products", "*", "-find", r"VC\Tools\MSVC\**\bin\Hostx64\x64\dumpbin.exe"])
        paths = found.strip().splitlines() if rc == 0 else []
        if not paths:
            return 1, f"FAIL: dumpbin is not on PATH and {vswhere} rc={rc} found none: {found.strip()}"
        dumper = [paths[-1].strip(), *dumper[1:]]
    rc, text = ctx.run([*dumper, ctx.library()])
    dump = ctx.artifact_dir / "library_exports.txt"
    dump.write_text(text, encoding="utf-8")
    names = assert_exports.parse_dump(text, dump_platform) if rc == 0 else None
    if names is None:
        return 1, f"FAIL: {' '.join(dumper)} rc={rc} gave no parsable export list (see {dump})"
    absent = [s for s in PRESENT_SYMBOLS if s not in names]
    back = [s for s in RETIRED_SYMBOLS if s in names]
    lines = [f"exports={len(names)} dump={dump}", f"positive controls missing={absent}", f"retired present={back}"]
    ok = not absent and not back
    lines.append(f"[RetiredSymbols SUMMARY] executed=1 skipped=0 failed={0 if ok else 1}")
    return (0 if ok else 1), "\n".join(lines)


def dist_equivalence(ctx):
    """Layers 2-3 compare the carrier-built macOS HEIF dist with the committed one
    (run_dist_equivalence.py accepts macos or linux; prepush seeds the dists)."""
    if HOST_SYSTEM != "Darwin":
        return SKIP_RC, "SKIP: dist equivalence layers 2-3 build the macOS carrier dist"
    if not ctx.dist_equivalence_args:
        return SKIP_RC, "SKIP: no baseline/carrier dist given (prepush seeds them; pass --dist-equivalence-args)"
    return ctx.run([ctx.python, TESTS / "run_dist_equivalence.py", *ctx.dist_equivalence_args])


def library_cases(ctx):
    return [
        Case("retired-symbols", retired_symbols),
        binary_case("test_abi_layout"),
        binary_case("test_raw_render_params"),
        binary_case("test_codec_roundtrip", out_dir("codec_roundtrip")),
        binary_case("test_yuv420_to_rgba"),
        binary_case("test_codec_heif", out_dir("codec_heif")),
        binary_case("test_heif_color", "native/tests/data/h1_sample.heic", "native/tests/data/h1_reference.rgba"),
        Case("dist-equivalence", dist_equivalence),
        binary_case("test_slot_config"),
    ]


# ---------------------------------------------------------------------------
# gpu-decode
# ---------------------------------------------------------------------------
def load_decode_matrix():
    sys.path.insert(0, str(TESTS))
    import run_decode_matrix
    return run_decode_matrix


def setup_gpu_decode(ctx):
    load_rc, load_text = load_decoder_library(ctx)
    if load_rc != 0:
        return load_rc, load_text
    matrix = load_decode_matrix()
    baselines = matrix._load_regression_baselines(TESTS / "kernel_regression_baselines.json")
    if not matrix._verify_fixture_hashes(baselines, REPO):
        return 1, "decode fixtures do not match native/tests/kernel_regression_baselines.json"
    return 0, (f"{load_text}; decode fixtures verified against kernel_regression_baselines.json; "
               f"build={ctx.build_dir}")


DECODE_MATRIX_HARNESSES = (  # (flag, binary); a missing binary becomes the runner's own opt-out
    ("--ffi-harness", "--no-ffi-harness", "dng_ffi_harness"),
    ("--device-handoff-harness", "--no-device-handoff-harness", "test_device_handoff"),
    ("--cfa-color-harness", "--no-bggr-case", "test_cfa_color"),
    ("--stage4-oriented-harness", "--no-stage4-oriented-harness", "test_stage4_oriented"),
    ("--encode-harness", "--no-encode-yuv420-case", "ceyx_encode_harness"),
)


def decode_matrix(ctx):
    """run_decode_matrix.py on the host; an absent harness binary is passed as
    its opt-out, which the matrix records as a non-declared skip (exit 2 = FAIL)."""
    argv = [ctx.python, TESTS / "run_decode_matrix.py", "--platform", "host", "--repo-root", REPO,
            "--test-decode", ctx.binary("test_decode"), "--output", ctx.artifact_dir / "decode_matrix.md",
            "--artifact-dir", REPO / "artifacts" / "host-decode-matrix"]
    for flag, opt_out, name in DECODE_MATRIX_HARNESSES:
        argv += [flag, ctx.binary(name)] if ctx.binary(name).is_file() else [opt_out]
    return ctx.run(argv)


def gpu_decode_cases(ctx):
    return [
        Case("decode-matrix", decode_matrix),
        merged_case("ceyx_kernel_tests", {"test_cfa_phase": [], "test_raw_bayer_kernel": [],
                                          "test_raw_xtrans_kernel": [], "test_raw_linear_rgb_kernel": []}),
        merged_case("ceyx_decode_tests", {
            # First, on a fresh process: it checks diagnostics are not left over from an earlier decode.
            "test_raw_diagnostics_freshness": [RAW_SAMPLE],
            # One sample per class (a missing class fails the case), then the
            # fixture that fails before Stage4.
            "test_ceyx_decode_into": [LOSSLESS, LOSSY, RAW_SAMPLE, XTRANS_SAMPLE, LINEAR_RGB_SAMPLE,
                                      "image_samples/raw_sample.arw.trunc.raw"],
            "test_raw_end_to_end": ["--manifest", MANIFEST],
            "test_raw_hardening": ["--manifest", MANIFEST],
            # One sample per layout class (Bayer, X-Trans, linear RGB); a missing file fails the case.
            "test_raw_sized_decode": [RAW_SAMPLE, XTRANS_SAMPLE, LINEAR_RGB_SAMPLE],
            "test_libraw_adapter": ["--manifest", MANIFEST],
        }),
        binary_case("test_stage4_yuv420_output"),
        binary_case("test_render_parameter_cache", RAW_SAMPLE),
        script_case("opcode-gpu-differ", "native/tests/run_opcode_gpu_differ.py", built("dng_opcode_gpu_differ"),
                    out_dir("opcode_gpu_differ")),
    ]


# ---------------------------------------------------------------------------
# memory
# ---------------------------------------------------------------------------
def setup_memory(ctx):
    return 0, "one fresh process per case"


def build_relative(ctx) -> str:
    return os.path.relpath(ctx.build_dir, REPO)


def memory_cases(ctx):
    return [
        binary_case("test_idle_funnel", RAW_SAMPLE),
        binary_case("test_persistent_device_arena"),
        binary_case("test_persistent_device_arena_shrink"),
        binary_case("test_concurrent_raw_decode_wrapped"),
        script_case("gpu-gates", "native/tests/run_gpu_gates.py", "all", "--build-dir", build_relative),
        script_case("colour-identity", "native/tests/run_colour_identity.py",
                    "--binary", built("test_concurrent_decode"), "--workdir", out_dir("colour_identity")),
    ]


# ---------------------------------------------------------------------------
# phone (android_device_gates.py owns the device side)
# ---------------------------------------------------------------------------
PHONE_CASE_RE = re.compile(r"^CASE (\S+) mode=(\S+) RC=(-?\d+) seconds=([\d.]+) log=(\S+)$")
PHONE_SETUP_PREFIX = "SETUP "


def phone_group(ctx) -> tuple:
    """android_device_gates.py as one child, its lines read as they arrive:
    `SETUP <text>` is the group's setup line, each `CASE ...` line one case."""
    argv = [ctx.python, SCRIPTS / "android_device_gates.py",
            "--log-dir", os.path.relpath(ctx.artifact_dir / "phone", REPO)]
    if ctx.adb_serial:
        argv += ["--serial", ctx.adb_serial]
    log = ctx.artifact_dir / "logs" / "phone.log"
    log.parent.mkdir(parents=True, exist_ok=True)
    counts = [0, 0, 0]
    setup_seen = False
    with open(log, "w", encoding="utf-8") as sink:
        proc = subprocess.Popen([str(a) for a in argv], cwd=REPO, env=ctx.env, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, errors="replace", creationflags=NO_WINDOW)
        for line in proc.stdout:
            sink.write(line)
            sink.flush()
            line = line.rstrip("\n")
            if line.startswith(PHONE_SETUP_PREFIX) and not setup_seen:
                setup_seen = True
                ctx.emit(f"[GROUP phone] setup {line[len(PHONE_SETUP_PREFIX):]}")
                continue
            m = PHONE_CASE_RE.match(line)
            if not m:
                continue
            case, mode, rc, seconds, case_log = m.groups()
            item = f"phone:{case}/{mode}"
            rc = int(rc)
            status = ("SKIP" if rc == SKIP_RC else "PASS" if rc == 0
                      else "PASS" if ctx.judge(item, rc, line, REPO / case_log) == 0 else "FAIL")
            if status == "SKIP":
                ctx.inner_skips.append((item, "declared skip"))
            ctx.timings.append((item, float(seconds)))
            record_check_times(ctx, item, (REPO / case_log).read_text(encoding="utf-8", errors="replace"))
            ctx.emit(f"[CASE {item}] rc={rc} {float(seconds):.1f}s -> {status} log={REPO / case_log}")
            counts[("PASS", "SKIP", "FAIL").index(status)] += 1
        rc = proc.wait()
    if not setup_seen:
        ctx.emit(f"[GROUP phone] setup FAILED: no setup line from android_device_gates.py (rc={rc}, see {log})")
        return 0, 0, 1
    if rc == SKIP_RC and not any(counts):
        ctx.inner_skips.append(("phone", "group declared a skip"))
        return 0, 1, 0
    if rc not in (0, SKIP_RC) and not counts[2]:
        ctx.emit(f"[GROUP phone] FAIL rc={rc} with no failing case line (see {log})")
        counts[2] += 1
    return counts[0] + counts[2], counts[1], counts[2]


# ---------------------------------------------------------------------------
# dart (flutter_groups.py owns the Flutter side)
# ---------------------------------------------------------------------------
FLUTTER_LOCK = threading.Lock()  # one Flutter package: pub get / test of the two groups never overlap


def dart_group(function_name: str) -> Callable:
    def run(ctx) -> tuple:
        sys.path.insert(0, str(TESTS))
        import flutter_groups
        with FLUTTER_LOCK:
            rc = getattr(flutter_groups, function_name)(ctx)
        return 1, 0, (1 if rc else 0)
    return run


# ---------------------------------------------------------------------------
# tooling
# ---------------------------------------------------------------------------
def setup_tooling(ctx):
    rc, text = ctx.run([ctx.python, "-m", "pytest", "--version"])
    return (0 if rc == 0 else 1), f"python={ctx.python} {text.strip() or 'pytest: no output'}"


def tooling_cases(ctx):
    return [script_case("python-tests", "native/scripts/run_python_tests.py"),
            script_case("pure-dart-libraries", "native/tests/check_pure_dart_libraries.py"),
            script_case("ci-guards", "native/scripts/ci.py", "guards")]


GROUPS = (
    Group("host", setup_host, host_cases),
    Group("library", setup_library, library_cases),
    Group("gpu-decode", setup_gpu_decode, gpu_decode_cases),
    Group("memory", setup_memory, memory_cases),
    Group("phone", None, whole=phone_group),
    Group("dart-hermetic", None, whole=dart_group("run_dart_hermetic")),
    Group("dart-dylib", None, whole=dart_group("run_dart_dylib")),
    Group("tooling", setup_tooling, tooling_cases),
)
GROUP_NAMES = tuple(g.name for g in GROUPS)
LANES = (("host", "dart-hermetic", "tooling"), ("library", "gpu-decode", "memory", "dart-dylib"), ("phone",))
assert sorted(n for lane in LANES for n in lane) == sorted(GROUP_NAMES), "every group is in exactly one lane"


# ---------------------------------------------------------------------------
# Preflight: before any group.
# ---------------------------------------------------------------------------
def missing_requirements(ctx) -> list:
    """Error lines (empty = every requirement imports in ctx.python)."""
    modules = []
    for line in (REPO / REQUIREMENTS).read_text(encoding="utf-8").splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        name = re.split(r"[=<>!~;\[ ]", line, maxsplit=1)[0].lower()
        if name not in REQUIREMENT_MODULES:
            return [f"{REQUIREMENTS} lists {name!r}, which REQUIREMENT_MODULES in run_tests.py does not map to a module"]
        modules.append(REQUIREMENT_MODULES[name])
    probe = "import importlib.util, sys; print(' '.join(m for m in sys.argv[1:] if importlib.util.find_spec(m) is None))"
    rc, out = ctx.run([ctx.python, "-c", probe, *modules])
    if rc != 0:
        return [f"cannot query modules in {ctx.python}: rc={rc} {out.strip()[-300:]}"]
    return [f"module {m!r} is missing in {ctx.python}; install: {INSTALL_COMMAND}" for m in out.split()]


def delay_waits(root: Path = REPO) -> list:
    """Error lines for fixed-delay waits in the test directories, and for
    recorded exceptions that no longer match a line."""
    found, unused = [], set(DELAY_EXCEPTIONS)
    listing = subprocess.run(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", *TEST_DIRS],
                             cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                             creationflags=NO_WINDOW)
    if listing.returncode != 0:
        return [f"cannot list the non-ignored test files: git ls-files rc={listing.returncode} {listing.stderr.strip()}"]
    for relative in sorted(set(listing.stdout.split("\0")) - {""}):
        path = root / relative
        if path.is_file() and path.suffix in SOURCE_SUFFIXES:
            for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                if not DELAY_PATTERN.search(line):
                    continue
                key = (relative, line.strip())
                if key in DELAY_EXCEPTIONS:
                    unused.discard(key)
                    continue
                found.append(f"fixed-delay wait in a test directory: {relative}:{number}: {line.strip()[:160]}")
    found += [f"recorded delay exception matches no line any more (remove it): {path}: {text}"
              for path, text in sorted(unused)]
    return found


def preflight(ctx) -> bool:
    errors = missing_requirements(ctx) + delay_waits()
    for error in errors:
        ctx.emit(f"[TESTS PREFLIGHT] FAIL: {error}")
    if not errors:
        ctx.emit(f"[TESTS PREFLIGHT] requirements import in {ctx.python}; no fixed-delay wait in {', '.join(TEST_DIRS)}")
    return not errors


# ---------------------------------------------------------------------------
# Runner.
# ---------------------------------------------------------------------------
def record_check_times(ctx, item: str, text: str):
    ctx.check_times += [(item, m.group(1), float(m.group(2))) for m in CHECK_TIME_RE.finditer(text)]


def verdict(ctx, item: str, case: Case, rc: int, text: str, log: Path) -> str:
    if rc == SKIP_RC:
        reason = next((line for line in reversed(text.splitlines()) if "SKIP" in line), "declared skip")
        ctx.inner_skips.append((item, reason.strip()[:200]))
        return "SKIP"
    if rc == 0 and case.binary:
        executed = [int(m.group(2)) for m in SUMMARY_RE.finditer(text)]
        pass_line = PASS_LINES.get(case.name)
        if pass_line is not None:
            if not re.search(pass_line, text, re.MULTILINE):
                rc, text = 1, text + f"\nFAIL: exit 0 but the pass line {pass_line!r} is missing (vacuous run)"
        elif not executed or max(executed) == 0:
            rc, text = 1, text + "\nFAIL: exit 0 but no SUMMARY line with executed > 0 (vacuous run)"
    record_check_times(ctx, item, text)
    for m in SUMMARY_RE.finditer(text):
        if int(m.group(3)) > 0:
            ctx.inner_skips.append((item, f"{m.group(1)} skipped={m.group(3)}"))
    if rc == 0:
        return "PASS"
    return "PASS" if ctx.judge(item, rc, text, log) == 0 else "FAIL"


def run_group(ctx, group: Group) -> tuple:
    """(executed, skipped, failed) case counts."""
    group_started = time.monotonic()
    if group.whole is not None:
        try:
            executed, skipped, failed = group.whole(ctx)
        except Exception as exc:  # a group that cannot start is a failed group, not a crashed run
            ctx.emit(f"[GROUP {group.name}] FAILED to run: {type(exc).__name__}: {exc}\n{traceback.format_exc()}")
            executed, skipped, failed = 0, 0, 1
        ctx.emit(f"[GROUP {group.name}] done {time.monotonic() - group_started:.1f}s "
                 f"executed={executed} skipped={skipped} failed={failed}")
        return executed, skipped, failed
    rc, description = group.setup(ctx)
    ctx.emit(f"[GROUP {group.name}] setup {description.splitlines()[0] if description else ''}")
    if rc == SKIP_RC:
        ctx.inner_skips.append((group.name, description))
        ctx.emit(f"[GROUP {group.name}] SKIP (declared): {description}")
        return 0, 1, 0
    if rc != 0:
        ctx.emit(f"[GROUP {group.name}] setup FAILED\n{description}")
        return 0, 0, 1
    counts = [0, 0, 0]
    for case in group.cases(ctx):
        item = f"{group.name}:{case.name}"
        log = ctx.artifact_dir / "logs" / f"{group.name}-{case.name}.log"
        log.parent.mkdir(parents=True, exist_ok=True)
        started = time.monotonic()
        ctx.last_command = "-"
        rc, text = case.run(ctx)
        seconds = time.monotonic() - started
        log.write_text(text, encoding="utf-8")
        status = verdict(ctx, item, case, rc, text, log)
        ctx.timings.append((item, seconds))
        ctx.emit(f"[CASE {item}] rc={rc} {seconds:.1f}s -> {status} log={log} cmd={ctx.last_command}")
        if status == "FAIL":
            ctx.emit(text[-4000:])
        counts[("PASS", "SKIP", "FAIL").index(status)] += 1
    executed, skipped, failed = counts[0] + counts[2], counts[1], counts[2]
    ctx.emit(f"[GROUP {group.name}] done {time.monotonic() - group_started:.1f}s "
             f"executed={executed} skipped={skipped} failed={failed}")
    return executed, skipped, failed


def run_lane(ctx, groups, totals: list):
    for group in groups:
        try:
            counts = run_group(ctx, group)
        except Exception as exc:  # reported, never lost with the thread
            ctx.emit(f"[GROUP {group.name}] CRASHED: {type(exc).__name__}: {exc}\n{traceback.format_exc()}")
            counts = (0, 0, 1)
        totals.append(counts)


def case_limit(item: str) -> float:
    return CASE_LIMITS[item][0] if item in CASE_LIMITS else CASE_LIMIT_SECONDS


def over_limit(ctx) -> int:
    """Lists the slowest cases; returns how many exceeded their limit."""
    ranked = sorted(ctx.timings, key=lambda timing: timing[1], reverse=True)
    for item, seconds in ranked[:SLOWEST_SHOWN]:
        ctx.emit(f"[TESTS SLOWEST] {seconds:.2f}s {item} (limit {case_limit(item):.1f}s)")
    over = [(item, seconds) for item, seconds in ranked if seconds > case_limit(item)]
    for item, seconds in over:
        ctx.emit(f"[TESTS OVER LIMIT] {item} took {seconds:.2f}s, limit {case_limit(item):.1f}s")
    return len(over)


def slow_checks(check_times) -> list:
    """(item, name, count, median, max) of each check over its limit: max above
    CASE_LIMIT_SECONDS unless it ran repeatedly with median below it and max
    within REPEATED_CHECK_MAX_SECONDS."""
    by_check: dict = {}
    for item, name, seconds in check_times:
        by_check.setdefault((item, name), []).append(seconds)
    slow = []
    for (item, name), runs in sorted(by_check.items()):
        longest, middle = max(runs), statistics.median(runs)
        if name in CHECK_LIMITS:
            if longest > CHECK_LIMITS[name][0]:
                slow.append((item, name, len(runs), middle, longest))
            continue
        repeated_ok = len(runs) > 1 and middle < CASE_LIMIT_SECONDS and longest <= REPEATED_CHECK_MAX_SECONDS
        if longest > CASE_LIMIT_SECONDS and not repeated_ok:
            slow.append((item, name, len(runs), middle, longest))
    return slow


def over_limit_checks(ctx) -> int:
    slow = slow_checks(ctx.check_times)
    for item, name, count, middle, longest in slow:
        ctx.emit(f"[TESTS CHECK OVER LIMIT] {item}: {name} count={count} median={middle:.3f}s max={longest:.3f}s "
                 f"(limit {CASE_LIMIT_SECONDS:.1f}s; repeated: median < {CASE_LIMIT_SECONDS:.1f}s and "
                 f"max <= {REPEATED_CHECK_MAX_SECONDS:.1f}s)")
    return len(slow)


PIPELINE_CACHE_ENV = "DNG_VK_PIPELINE_CACHE_PATH"  # Vulkan pipeline cache file (memory-only when unset)


def run_groups(ctx, names) -> int:
    lock = threading.Lock()
    emit_unlocked = ctx.emit

    def emit(line):
        with lock:
            emit_unlocked(line)
    ctx.emit = emit
    if not preflight(ctx) or ({"host", "gpu-decode"} & set(names) and not prepare_corpus(ctx)):
        ctx.emit("[TESTS SUMMARY] executed=0 skipped=0 failed=1 over_limit=0")
        return 1
    # One cache file per run: every child process of the run reuses the pipelines compiled before it.
    ctx.env[PIPELINE_CACHE_ENV] = str(ctx.artifact_dir / "vk_pipeline_cache.bin")
    by_name = {g.name: g for g in GROUPS}
    totals: list = []
    threads = []
    for lane in LANES:
        groups = [by_name[n] for n in lane if n in names]
        if groups:
            # Own context per lane (its last_command); emit, skips and timings are shared.
            lane_ctx = dataclasses.replace(ctx, last_command="")
            threads.append(threading.Thread(target=run_lane, args=(lane_ctx, groups, totals), name=lane[0]))
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    executed, skipped, failed = (sum(counts[i] for counts in totals) for i in range(3))
    for where, name in ctx.inner_skips:
        ctx.emit(f"[TESTS SKIP] {where}: {name}")
    over = over_limit(ctx) + over_limit_checks(ctx)
    ctx.emit(f"[TESTS SUMMARY] executed={executed} skipped={len(ctx.inner_skips)} failed={failed} over_limit={over}")
    if failed or over:
        return 1
    return SKIP_RC if executed == 0 and skipped else 0


def add_arguments(ap):
    ap.add_argument("--group", action="append", choices=GROUP_NAMES, help="repeatable; default: every group")
    ap.add_argument("--build-dir", default="native/build", help="repo-relative")
    ap.add_argument("--artifact-dir", default="artifacts/run_tests",
                    help="repo-relative scratch (a linked worktree's artifacts/ is shared, see worktree_outputs.py)")
    ap.add_argument("--adb-serial", default=os.environ.get("ADB_SERIAL"),
                    help="phone group: the device to use (default: the first authorized one)")
    ap.add_argument("--python", default=sys.executable, help="interpreter for Python children")
    ap.add_argument("--dist-equivalence-args", nargs=argparse.REMAINDER, default=[],
                    help="library group: run_dist_equivalence.py arguments (prepush seeds the dists)")


def context(args, **overrides) -> GroupContext:
    sys.path.insert(0, str(SCRIPTS))
    import worktree_outputs
    worktree_outputs.ensure_worktree_output_links(REPO)
    import worktree_guard
    worktree_guard.require_small_worktree_footprint()
    artifact_dir = REPO / args.artifact_dir
    worktree_guard.require_under_output_root("artifact", artifact_dir)
    if artifact_dir.exists():
        shutil.rmtree(artifact_dir)
    artifact_dir.mkdir(parents=True)
    # Children write to log files; without UTF-8 a cp950/cp1252 Windows locale aborts them on non-ASCII output.
    sys.path.insert(0, str(SCRIPTS))
    import prepush
    return GroupContext(repo_root=REPO, build_dir=(REPO / args.build_dir).resolve(), artifact_dir=artifact_dir,
                        env={**os.environ, **prepush.CHILD_ENV_OVERRIDES}, python=args.python, adb_serial=args.adb_serial,
                        dist_equivalence_args=args.dist_equivalence_args, **overrides)


def main(argv=None) -> int:
    # Child output holds any character; a console code page (Windows cp950) must not abort the lane printing it.
    # The exact text goes to run_tests.log (UTF-8).
    sys.stdout.reconfigure(errors="replace")
    sys.stderr.reconfigure(errors="replace")
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    add_arguments(ap)
    args = ap.parse_args(argv)
    ctx = context(args)
    with open(ctx.artifact_dir / "run_tests.log", "w", encoding="utf-8") as log:
        def emit(line):
            print(line, flush=True)
            log.write(line + "\n")
            log.flush()
        ctx.emit = emit
        emit(f"[TESTS RUN] argv={' '.join(sys.argv)} cwd={os.getcwd()}")
        started = time.monotonic()
        rc = run_groups(ctx, args.group or GROUP_NAMES)
        wall = time.monotonic() - started
        if wall > TOTAL_BUDGET_SECONDS:
            emit(f"[TESTS OVER BUDGET] the run took {wall:.1f}s, budget {TOTAL_BUDGET_SECONDS:.0f}s")
            rc = 1
        emit(f"[TESTS RUN] rc={rc} {wall:.1f}s budget={TOTAL_BUDGET_SECONDS:.0f}s")
    return rc


if __name__ == "__main__":
    sys.exit(main())
