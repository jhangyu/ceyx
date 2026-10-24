#!/usr/bin/env python3
"""Every kept native test, run in groups that share one setup.

  python3 native/tests/run_tests.py [--group G ...] [--build-dir native/build]
                                    [--adb-serial SERIAL] [--python PYTHON]
                                    [--exclude-case GROUP:CASE ...]
                                    [--reference-build DIR] [--reference-android-build DIR]

Groups (default: every group, in this order). Each group prints its
`[GROUP <name>] setup ...` line exactly once, then one `[CASE <group>/<case>]`
line per case:
  host         corpus manifest verified once; pure CPU test binaries
  library      the decoder library built and loadable; tests that link it
               without decoding on the GPU
  gpu-decode   decode fixtures verified once; the decode matrix (with its FFI,
               hand-off, colour, sized, oriented and encode harness cases) and
               the GPU decode test binaries, serial on one GPU
  memory       one fresh process per case (the process is the measured object):
               reclaim tests, the GPU gates, colour identity, throughput last
  reference    decode outputs of this build byte-identical to a reference
               build (--reference-build: another checkout's build dir) over the
               whole sample corpus, one case per GPU memory mode; declared skip
               without --reference-build
  phone        one adb device, one Android build, one push (android_device_gates.py);
               --reference-android-build adds its reference case
  docker       Linux Vulkan in a container (not implemented: declared skip)
  dart-hermetic, dart-dylib
               the Ceyx plugin's Dart tests (flutter_groups.py)
  tooling      the build/CI tooling's Python tests (run_python_tests.py) and
               the repo-static guards (ci.py guards)

--exclude-case GROUP:CASE turns a case into a declared skip (for example
memory:throughput and phone:throughput, the long-run timing gates).

From the command line, every line printed is also written to <artifact-dir>/run_tests.log: one
`[CASE ...]` line per case with its rc, duration and command, one
`[GROUP ...] done` line per group with its duration, then the summary.

Case verdict, from the case's own exit code: 0 = pass; 77 = declared skip
(the reason line is printed and listed); anything else = fail. A test binary
that exits 0 must also print a `[<X> SUMMARY] executed=<n>` line with n > 0,
or, for a binary without that line, its own final pass line (PASS_LINES).
A missing binary fails its case. Summary line, then (command line only) the run's exit code and wall time:
  [TESTS SUMMARY] executed=<n> skipped=<m> failed=<k>
  [TESTS RUN] rc=<rc> <seconds>s
Exit: 1 if a case or a setup failed, else 77 if nothing ran but a declared
skip, else 0.

Callers that need to quarantine a known host failure (prepush) pass a
`judge(item, rc, text, log) -> 0|1` through GroupContext; the item of a case
is `<group>:<case>`.
"""
import argparse
import ctypes
import os
import platform
import re
import shutil
import subprocess
import sys
import time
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
THROUGHPUT_BASELINE = "native/tests/data/throughput_baseline.json"
SUMMARY_RE = re.compile(r"^\[([^\]]+) SUMMARY\] executed=(\d+) skipped=(\d+)", re.MULTILINE)
# Test binaries that print no SUMMARY line: the final line each prints only
# after every check of the run passed (proves the exit 0 is not a vacuous run).
PASS_LINES = {
    "test_raw_contract_abi": r"^\[RawContractABI\] ALL PASS$",
    "test_ceyx_orient": r"^\[CeyxOrient\] All tests passed! \(0 failures\)$",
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


def strict_judge(item: str, rc: int, text: str, log: Path) -> int:
    return 1 if rc else 0


@dataclass
class GroupContext:
    repo_root: Path
    build_dir: Path  # absolute
    artifact_dir: Path  # scratch for logs, dumps and reports
    env: dict
    python: str  # interpreter for Python children (needs Pillow + numpy for the encode case)
    adb_serial: Optional[str] = None
    emit: Callable = field(default=lambda line: print(line, flush=True))
    judge: Callable = strict_judge
    inner_skips: list = field(default_factory=list)  # (where, name)
    dist_equivalence_args: list = field(default_factory=list)  # library group: run_dist_equivalence.py argv
    exclude_cases: list = field(default_factory=list)  # "<group>:<case>" items run as declared skips
    reference_build: Optional[Path] = None  # reference group: the reference checkout's build dir
    reference_android_build: Optional[Path] = None  # phone group: the reference checkout's Android build dir
    last_command: str = ""  # the argv of the latest run(), for the case line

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
    whole: Optional[Callable] = None  # (ctx) -> rc; the group runs itself (prints its own setup line)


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
def setup_host(ctx):
    rc, text = ctx.run([ctx.python, TESTS / "verify_raw_corpus.py", "--manifest", MANIFEST])
    last = text.strip().splitlines()[-1] if text.strip() else ""
    return (0 if rc == 0 else 1), f"corpus manifest {MANIFEST}: {last}" + ("" if rc == 0 else "\n" + text)


def host_cases(ctx):
    return [
        binary_case("test_raw_contract_abi"),
        binary_case("test_raw_layout_contract"),
        binary_case("test_raw_file_router"),
        binary_case("test_raw_auto_exposure"),
        binary_case("test_ceyx_orient"),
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


def setup_library(ctx):
    lib = ctx.library()
    if not lib.is_file():
        return 1, f"decoder library not built: {lib}"
    try:
        ctypes.CDLL(str(lib))
    except OSError as exc:
        return 1, f"decoder library does not load: {lib}: {exc}"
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
    (run_dist_equivalence.py accepts macos or linux; the Linux leg is the docker group's)."""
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
    matrix = load_decode_matrix()
    baselines = matrix._load_regression_baselines(TESTS / "kernel_regression_baselines.json")
    if not matrix._verify_fixture_hashes(baselines, REPO):
        return 1, "decode fixtures do not match native/tests/kernel_regression_baselines.json"
    return 0, f"decode fixtures verified against kernel_regression_baselines.json; build={ctx.build_dir}"


DECODE_MATRIX_HARNESSES = (  # (flag, binary); a missing binary becomes the runner's own opt-out
    ("--ffi-harness", "--no-ffi-harness", "dng_ffi_harness"),
    ("--device-handoff-harness", "--no-device-handoff-harness", "test_device_handoff"),
    ("--cfa-color-harness", "--no-bggr-case", "test_cfa_color"),
    ("--sized-decode-harness", "--no-sized-decode-harness", "test_sized_decode"),
    ("--stage4-oriented-harness", "--no-stage4-oriented-harness", "test_stage4_oriented"),
    ("--encode-harness", "--no-encode-yuv420-case", "ceyx_encode_harness"),
)


def decode_matrix(ctx):
    """run_decode_matrix.py on the host; an absent harness binary is passed as
    its opt-out, which the matrix records as a non-declared skip (exit 2 = FAIL)."""
    argv = [ctx.python, TESTS / "run_decode_matrix.py", "--platform", "host", "--repo-root", REPO,
            "--test-decode", ctx.binary("test_decode"), "--output", ctx.artifact_dir / "decode_matrix.md"]
    for flag, opt_out, name in DECODE_MATRIX_HARNESSES:
        argv += [flag, ctx.binary(name)] if ctx.binary(name).is_file() else [opt_out]
    return ctx.run(argv)


def sized_raw_files(ctx):
    """Owner-supplied decodable RAW samples of the corpus manifest that are present."""
    sys.path.insert(0, str(TESTS))
    from verify_raw_corpus import load_corpus
    layouts = {"bayer2x2", "xtrans6x6", "linear_rgb"}
    return [s["path"] for s in load_corpus(REPO / MANIFEST)
            if s.get("expect_error") == "kRawSuccess" and s.get("expect_layout") in layouts
            and s.get("extension") != "dng" and (REPO / s["path"]).is_file()]


def decode_tests(ctx):
    files = sized_raw_files(ctx)
    cases = {
        # First, on a fresh process: it checks diagnostics are not left over from an earlier decode.
        "test_raw_diagnostics_freshness": [RAW_SAMPLE],
        # One sample per class (a missing class fails the case), then the
        # fixture that fails before Stage4.
        "test_ceyx_decode_into": [LOSSLESS, LOSSY, RAW_SAMPLE, XTRANS_SAMPLE, LINEAR_RGB_SAMPLE,
                                  "image_samples/raw_corpus/raw_sample.arw.trunc.raw"],
        "test_raw_end_to_end": ["--manifest", MANIFEST],
        "test_raw_hardening": ["--manifest", MANIFEST],
        "test_raw_sized_decode": files,
        "test_libraw_adapter": ["--manifest", MANIFEST],
    }
    if not files:
        return 1, "FAIL: no decodable RAW sample of the corpus manifest is present for test_raw_sized_decode"
    return merged_case("ceyx_decode_tests", cases).run(ctx)


def gpu_decode_cases(ctx):
    return [
        Case("decode-matrix", decode_matrix),
        merged_case("ceyx_kernel_tests", {"test_cfa_phase": [], "test_raw_bayer_kernel": [],
                                          "test_raw_xtrans_kernel": [], "test_raw_linear_rgb_kernel": []}),
        Case("ceyx_decode_tests", decode_tests, binary=True),
        binary_case("test_stage4_yuv420_output"),
        binary_case("test_render_parameter_cache", RAW_SAMPLE),
    ]


# ---------------------------------------------------------------------------
# memory
# ---------------------------------------------------------------------------
def setup_memory(ctx):
    baseline = REPO / THROUGHPUT_BASELINE
    return 0, (f"one fresh process per case; throughput baseline {THROUGHPUT_BASELINE} "
               f"{'present' if baseline.is_file() else 'absent (the throughput case declares a skip)'}")


def build_relative(ctx) -> str:
    return os.path.relpath(ctx.build_dir, REPO)


def memory_cases(ctx):
    return [
        binary_case("test_virtual_region"),
        binary_case("test_dng_slot_decommit"),
        binary_case("test_idle_funnel", "image_samples/raw_corpus/DXT50003.RAF"),
        binary_case("test_persistent_device_arena"),
        binary_case("test_persistent_device_arena_shrink"),
        binary_case("test_concurrent_raw_decode_wrapped"),
        script_case("gpu-gates", "native/tests/run_gpu_gates.py", "all", "--build-dir", build_relative),
        script_case("colour-identity", "native/tests/run_colour_identity.py",
                    "--binary", built("test_concurrent_decode"), "--workdir", out_dir("colour_identity")),
        # Last and alone: a timing gate.
        script_case("throughput", "native/tests/run_parallel_bench.py", "--baseline", REPO / THROUGHPUT_BASELINE,
                    "--dng-binary", built("test_concurrent_decode"), "--raw-binary", built("probe_concurrent_raw"),
                    "--workdir", out_dir("throughput")),
    ]


# ---------------------------------------------------------------------------
# reference (also used by the phone group's reference case)
# ---------------------------------------------------------------------------
MEMORY_MODE_ENV = "CEYX_GPU_MEMORY_MODEL"  # read by native/src/pipeline/gpu_capability.cpp; "" = no override
MEMORY_MODES = {"default": "", "discrete": "discrete"}
REFERENCE_HARNESS = "dng_ffi_harness"
REFERENCE_RC_FILE = "rc"  # each decode's exit code, compared like an output


def reference_corpus(repo_root: Path) -> list:
    """Every sample under image_samples. Inputs a decoder rejects stay in: both builds must reject them alike."""
    return sorted(p for p in (repo_root / "image_samples").rglob("*")
                  if p.is_file() and not p.name.startswith(".") and p.suffix not in (".md", ".json"))


def compare_decode_outputs(current: Path, reference: Path) -> tuple:
    """(rc, report) for two output trees: every *_render.raw and every recorded exit code must be
    byte-identical and present on both sides."""
    def collect(root):
        return {p.relative_to(root): p for p in root.rglob("*")
                if p.name == REFERENCE_RC_FILE or p.name.endswith("_render.raw")}
    ours, theirs = collect(current), collect(reference)
    lines, failed = [], 0
    for key in sorted(set(ours) | set(theirs)):
        if key not in ours or key not in theirs:
            lines.append(f"MISSING {key} in {'current' if key not in ours else 'reference'}")
            failed += 1
            continue
        a, b = ours[key].read_bytes(), theirs[key].read_bytes()
        differing = 0 if a == b else abs(len(a) - len(b)) + sum(x != y for x, y in zip(a, b))
        lines.append(f"COMPARE {key} bytes={len(a)} differing={differing}")
        failed += differing != 0
    outputs = sum(1 for key in ours if key.name != REFERENCE_RC_FILE)
    lines.append(f"[Reference SUMMARY] executed={outputs} skipped=0 failed={failed}")
    return (1 if failed or not outputs else 0), "\n".join(lines)


def setup_reference(ctx):
    if ctx.reference_build is None:
        return SKIP_RC, "no --reference-build given"
    missing = [str(p) for p in (ctx.binary(REFERENCE_HARNESS), ctx.reference_build / REFERENCE_HARNESS)
               if not p.is_file()]
    if missing:
        return 1, f"harness not built: {missing}"
    corpus = reference_corpus(ctx.repo_root)
    if not corpus:
        return 1, "no sample under image_samples"
    return 0, (f"{len(corpus)} samples; current={ctx.binary(REFERENCE_HARNESS)} "
               f"reference={ctx.reference_build / REFERENCE_HARNESS}")


def reference_case(mode: str) -> Case:
    """Decode the corpus once with each build in one memory mode; compare the outputs."""
    def run(ctx):
        root = ctx.artifact_dir / "reference" / mode  # the harness's --repo-root; it saves only under <root>/artifacts
        log = []
        for build, harness in (("current", ctx.binary(REFERENCE_HARNESS)),
                               ("reference", ctx.reference_build / REFERENCE_HARNESS)):
            for sample in reference_corpus(ctx.repo_root):
                out = root / "artifacts" / build / sample.relative_to(ctx.repo_root)
                out.mkdir(parents=True, exist_ok=True)
                rc, text = ctx.run([harness, sample, "1", "--save-raw", out, "--repo-root", root],
                                   env={MEMORY_MODE_ENV: MEMORY_MODES[mode]})
                (out / REFERENCE_RC_FILE).write_text(str(rc))
                (out / "harness.log").write_text(text, encoding="utf-8")
                log.append(f"DECODE {build} {sample.relative_to(ctx.repo_root)} rc={rc}")
        rc, report = compare_decode_outputs(root / "artifacts" / "current", root / "artifacts" / "reference")
        ctx.last_command = (f"{REFERENCE_HARNESS} <sample> 1 --save-raw <dir> --repo-root {root} "
                            f"({MEMORY_MODE_ENV}={MEMORY_MODES[mode]!r}) per build and sample")
        return rc, "\n".join(log) + "\n" + report
    return Case(mode, run, binary=True)


def reference_cases(ctx):
    return [reference_case(mode) for mode in MEMORY_MODES]


# ---------------------------------------------------------------------------
# phone
# ---------------------------------------------------------------------------
def phone_group(ctx):
    sys.path.insert(0, str(SCRIPTS))
    import android_device_gates
    argv = ["--build", "--log-dir", os.path.relpath(ctx.artifact_dir / "phone", REPO)]
    if ctx.adb_serial:
        argv += ["--serial", ctx.adb_serial]
    wanted = [*android_device_gates.DEFAULT_CASES, *(["reference"] if ctx.reference_android_build else [])]
    cases = [case for case in wanted if f"phone:{case}" not in ctx.exclude_cases]
    for case in sorted(set(wanted) - set(cases)):
        ctx.inner_skips.append((f"phone:{case}", "excluded by --exclude-case"))
    if not cases:
        ctx.emit("[GROUP phone] setup every case excluded by --exclude-case")
        return SKIP_RC
    argv += ["--cases", *cases]
    if "reference" in cases:
        argv += ["--reference-build-dir", str(ctx.reference_android_build)]
    return android_device_gates.main(argv, announce=lambda text: ctx.emit(f"[GROUP phone] setup {text}"))


# ---------------------------------------------------------------------------
# docker
# ---------------------------------------------------------------------------
def setup_docker(ctx):
    return SKIP_RC, ("not implemented: no Linux build leg exists yet (prepush reports Linux as unimplemented); "
                     "the Linux Vulkan GPU gates and throughput need one container with a Linux Ceyx build")


# ---------------------------------------------------------------------------
# dart (flutter_groups.py owns the Flutter side)
# ---------------------------------------------------------------------------
def dart_group(function_name: str) -> Callable:
    def run(ctx):
        sys.path.insert(0, str(TESTS))
        import flutter_groups
        return getattr(flutter_groups, function_name)(ctx)
    return run


# ---------------------------------------------------------------------------
# tooling
# ---------------------------------------------------------------------------
def setup_tooling(ctx):
    rc, text = ctx.run([ctx.python, "-m", "pytest", "--version"])
    return (0 if rc == 0 else 1), f"python={ctx.python} {text.strip() or 'pytest: no output'}"


def tooling_cases(ctx):
    return [script_case("python-tests", "native/scripts/run_python_tests.py"),
            script_case("ci-guards", "native/scripts/ci.py", "guards")]


GROUPS = (
    Group("host", setup_host, host_cases),
    Group("library", setup_library, library_cases),
    Group("gpu-decode", setup_gpu_decode, gpu_decode_cases),
    Group("memory", setup_memory, memory_cases),
    Group("reference", setup_reference, reference_cases),
    Group("phone", None, whole=phone_group),
    Group("docker", setup_docker),
    Group("dart-hermetic", None, whole=dart_group("run_dart_hermetic")),
    Group("dart-dylib", None, whole=dart_group("run_dart_dylib")),
    Group("tooling", setup_tooling, tooling_cases),
)
GROUP_NAMES = tuple(g.name for g in GROUPS)


# ---------------------------------------------------------------------------
# Runner.
# ---------------------------------------------------------------------------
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
            rc = group.whole(ctx)
        except Exception as exc:  # a group that cannot start is a failed group, not a crashed run
            ctx.emit(f"[GROUP {group.name}] FAILED to run: {type(exc).__name__}: {exc}")
            rc = 1
        status = "PASS" if rc == 0 else "SKIP" if rc == SKIP_RC else "FAIL"
        if status == "SKIP":
            ctx.inner_skips.append((group.name, "group declared a skip"))
        ctx.emit(f"[GROUP {group.name}] done rc={rc} {time.monotonic() - group_started:.1f}s -> {status}")
        return (status != "SKIP"), (status == "SKIP"), (status == "FAIL")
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
        if item in ctx.exclude_cases:
            rc, text = SKIP_RC, "SKIP: excluded by --exclude-case"
        else:
            rc, text = case.run(ctx)
        log.write_text(text, encoding="utf-8")
        status = verdict(ctx, item, case, rc, text, log)
        ctx.emit(f"[CASE {item}] rc={rc} {time.monotonic() - started:.1f}s -> {status} log={log} "
                 f"cmd={ctx.last_command}")
        if status == "FAIL":
            ctx.emit(text[-4000:])
        counts[("PASS", "SKIP", "FAIL").index(status)] += 1
    executed, skipped, failed = counts[0] + counts[2], counts[1], counts[2]
    ctx.emit(f"[GROUP {group.name}] done {time.monotonic() - group_started:.1f}s "
             f"executed={executed} skipped={skipped} failed={failed}")
    return executed, skipped, failed


PIPELINE_CACHE_ENV = "DNG_VK_PIPELINE_CACHE_PATH"  # Vulkan pipeline cache file (memory-only when unset)


def run_groups(ctx, names) -> int:
    # One cache file per run: every child process of the run reuses the pipelines compiled before it.
    ctx.env[PIPELINE_CACHE_ENV] = str(ctx.artifact_dir / "vk_pipeline_cache.bin")
    totals = [0, 0, 0]
    for group in GROUPS:
        if group.name in names:
            for i, n in enumerate(run_group(ctx, group)):
                totals[i] += n
    executed, skipped, failed = totals
    for where, name in ctx.inner_skips:
        ctx.emit(f"[TESTS SKIP] {where}: {name}")
    ctx.emit(f"[TESTS SUMMARY] executed={executed} skipped={skipped} failed={failed}")
    if failed:
        return 1
    return SKIP_RC if executed == 0 and skipped else 0


def add_arguments(ap):
    ap.add_argument("--group", action="append", choices=GROUP_NAMES, help="repeatable; default: every group")
    ap.add_argument("--build-dir", default="native/build", help="repo-relative")
    ap.add_argument("--artifact-dir", default="native/scripts/tmp/run_tests", help="repo-relative scratch")
    ap.add_argument("--adb-serial", default=os.environ.get("ADB_SERIAL"),
                    help="phone group: the device to use (required when more than one is attached)")
    ap.add_argument("--python", default=sys.executable, help="interpreter for Python children")
    ap.add_argument("--exclude-case", action="append", default=[], metavar="GROUP:CASE",
                    help="repeatable; the case becomes a declared skip (e.g. memory:throughput, phone:throughput)")
    ap.add_argument("--reference-build", type=Path,
                    help="reference group: the reference checkout's host build dir (holds dng_ffi_harness)")
    ap.add_argument("--reference-android-build", type=Path,
                    help="phone group: the reference checkout's Android build dir (dng_ffi_harness_android + .so)")
    ap.add_argument("--dist-equivalence-args", nargs=argparse.REMAINDER, default=[],
                    help="library group: run_dist_equivalence.py arguments (prepush seeds the dists)")


def context(args, **overrides) -> GroupContext:
    artifact_dir = REPO / args.artifact_dir
    if artifact_dir.exists():
        shutil.rmtree(artifact_dir)
    artifact_dir.mkdir(parents=True)
    return GroupContext(repo_root=REPO, build_dir=(REPO / args.build_dir).resolve(), artifact_dir=artifact_dir,
                        env=dict(os.environ), python=args.python, adb_serial=args.adb_serial,
                        dist_equivalence_args=args.dist_equivalence_args, exclude_cases=args.exclude_case,
                        reference_build=args.reference_build and args.reference_build.resolve(),
                        reference_android_build=args.reference_android_build and args.reference_android_build.resolve(),
                        **overrides)


def main(argv=None) -> int:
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
        emit(f"[TESTS RUN] rc={rc} {time.monotonic() - started:.1f}s")
    return rc


if __name__ == "__main__":
    sys.exit(main())
