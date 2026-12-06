#!/usr/bin/env python3
import argparse
from collections import deque
import ctypes
import os
import queue
import shutil
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Optional

import worktree_outputs


def print_dependency_hints(native_dir: Path, build_dir: Path, last_step: str) -> None:
    cmake_file = native_dir / "CMakeLists.txt"
    print(f"[HINT] Check: {cmake_file}", file=sys.stderr)

    import re as _re
    # W5-6 / TD-25: step_map now uses regex patterns so partial / reworded
    # AOT step names still match correctly.
    step_map = [
        (_re.compile(r"Rectilinear Warp", _re.IGNORECASE), "dng_warp_aot_target"),
        (_re.compile(r"Stage4.*Render|Halide AOT Stage4", _re.IGNORECASE), "dng_render_aot_target"),
        (_re.compile(r"No-?Map Render", _re.IGNORECASE), "dng_render_nomap_aot_target"),
        (_re.compile(r"Maps.*NoEncod|Maps-?NoEncoding", _re.IGNORECASE), "dng_render_maps_noencode_aot_target"),
        (_re.compile(r"Tail Render", _re.IGNORECASE), "dng_render_tail_aot_target"),
        (_re.compile(r"Tone.*Tail|ToneTail", _re.IGNORECASE), "dng_render_tonetail_aot_target"),
        (_re.compile(r"Demosaic.*Warp|fused.*demosaic", _re.IGNORECASE), "dng_demosaic_warp_aot_target"),
    ]
    for pattern, target in step_map:
        if pattern.search(last_step):
            build_make = build_dir / "CMakeFiles" / f"{target}.dir" / "build.make"
            print(f"[HINT] Check generated rule: {build_make}", file=sys.stderr)
            return


def print_known_issue_hints(lines: list[str], suspected_step: str) -> None:
    joined = "\n".join(lines)

    if "Generating Halide AOT Rectilinear Warp" in suspected_step:
        print(
            "[HINT] Warp AOT is the current long-running step. If this repeats often, "
            "check RectilinearWarpGenerator schedule complexity (tile/unroll/vectorize) to reduce codegen load.",
            file=sys.stderr,
        )

    if "Killed: 9" in joined:
        print(
            "[HINT] Build subprocess was killed (signal 9). This is often manual kill by user.",
            file=sys.stderr,
        )

    if "Undefined symbols for architecture arm64" in joined and "_halide_" in joined:
        print(
            "[HINT] Halide runtime symbols are missing at link time. Check AOT target/runtime pairing: "
            "rectilinear_warp should usually use target=${AOT_TARGET} (not -no_runtime), "
            "while stage4 kernels may use -no_runtime when Halide runtime is linked separately.",
            file=sys.stderr,
        )


BUILD_TREE_MEMORY_FRACTION_OF_PHYSICAL_RAM = 0.25
# Parallel jobs are capped so their summed worst-case memory fits the build-tree
# limit above: a 28-core host with 16 GB killed the build at the limit (measured
# 2026-11-22, 92 processes, 7.7 GB resident vs a 4.2 GB limit; largest cc1plus
# 0.46 GB). 1 GiB per job leaves headroom for the heaviest translation units.
BUILD_JOB_MEMORY_BUDGET_BYTES = 1024 ** 3
MEMORY_SAMPLE_INTERVAL_SEC = 2.0
MEMORY_LIMIT_EXIT_CODE = 125
IDLE_TIMEOUT_EXIT_CODE = 124
KILL_WAIT_SEC = 5
OFFENDING_PROCESS_REPORT_COUNT = 5
WINDOWS_PROCESS_LISTING_COMMAND = (
    "Get-CimInstance Win32_Process | ForEach-Object "
    '{ "$($_.ProcessId) $($_.ParentProcessId) $($_.WorkingSetSize) $($_.Name)" }'
)
NO_WINDOW_FLAG = getattr(subprocess, "CREATE_NO_WINDOW", 0)
IS_WINDOWS = os.name == "nt"

# Set once by main() from --build-tree-memory-limit-gib before any build runs.
# None means "default_build_tree_memory_limit_bytes()".
build_tree_memory_limit_bytes: Optional[int] = None


def physical_memory_bytes() -> int:
    if IS_WINDOWS:
        import ctypes

        class MemoryStatus(ctypes.Structure):
            _fields_ = [
                ("length", ctypes.c_ulong), ("load", ctypes.c_ulong),
                ("total_physical", ctypes.c_ulonglong), ("avail_physical", ctypes.c_ulonglong),
                ("total_page_file", ctypes.c_ulonglong), ("avail_page_file", ctypes.c_ulonglong),
                ("total_virtual", ctypes.c_ulonglong), ("avail_virtual", ctypes.c_ulonglong),
                ("avail_extended_virtual", ctypes.c_ulonglong),
            ]

        status = MemoryStatus()
        status.length = ctypes.sizeof(MemoryStatus)
        if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):  # type: ignore[attr-defined]
            raise OSError("GlobalMemoryStatusEx failed: expected physical RAM size, got an error")
        return status.total_physical
    return os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")


def default_build_tree_memory_limit_bytes() -> int:
    return int(physical_memory_bytes() * BUILD_TREE_MEMORY_FRACTION_OF_PHYSICAL_RAM)


def build_job_count(cpu_count: int, memory_limit_bytes: int) -> int:
    """Parallel build jobs: every core, but no more than the memory limit can hold."""
    return max(1, min(cpu_count, memory_limit_bytes // BUILD_JOB_MEMORY_BUDGET_BYTES))


def list_processes() -> list[tuple[int, int, int, str]]:
    """Snapshot of (pid, parent pid, resident bytes, name) for every process."""
    if IS_WINDOWS:
        command = ["powershell", "-NoProfile", "-Command", WINDOWS_PROCESS_LISTING_COMMAND]
        resident_scale = 1
    else:
        command = ["ps", "-axo", "pid=,ppid=,rss=,comm="]
        resident_scale = 1024  # ps reports KiB
    done = subprocess.run(command, capture_output=True, text=True, creationflags=NO_WINDOW_FLAG)
    if done.returncode != 0:
        raise RuntimeError(
            f"process listing {command} failed: expected rc=0, got rc={done.returncode}, "
            f"stderr={done.stderr.strip()!r}"
        )
    processes = []
    for line in done.stdout.splitlines():
        fields = line.split(None, 3)
        if len(fields) == 4:
            processes.append((int(fields[0]), int(fields[1]), int(fields[2]) * resident_scale, fields[3]))
    return processes


JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x2000
JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS = 9
JOB_OBJECT_PROCESS_ID_LIST_CLASS = 3
JOB_PROCESS_ID_LIST_CAPACITY = 4096
JOB_TERMINATE_EXIT_CODE = 1
CREATE_SUSPENDED = 0x4
PROCESS_TERMINATE = 0x1
PROCESS_SET_QUOTA = 0x100
PROCESS_SUSPEND_RESUME = 0x800


class JobBasicLimits(ctypes.Structure):
    _fields_ = [
        ("per_process_user_time", ctypes.c_longlong), ("per_job_user_time", ctypes.c_longlong),
        ("limit_flags", ctypes.c_ulong), ("minimum_working_set", ctypes.c_size_t),
        ("maximum_working_set", ctypes.c_size_t), ("active_process_limit", ctypes.c_ulong),
        ("affinity", ctypes.c_size_t), ("priority_class", ctypes.c_ulong), ("scheduling_class", ctypes.c_ulong),
    ]


class JobExtendedLimits(ctypes.Structure):
    _fields_ = [
        ("basic", JobBasicLimits), ("io_counters", ctypes.c_ulonglong * 6),
        ("process_memory_limit", ctypes.c_size_t), ("job_memory_limit", ctypes.c_size_t),
        ("peak_process_memory", ctypes.c_size_t), ("peak_job_memory", ctypes.c_size_t),
    ]


class JobProcessIdList(ctypes.Structure):
    _fields_ = [
        ("assigned_count", ctypes.c_ulong), ("listed_count", ctypes.c_ulong),
        ("process_ids", ctypes.c_size_t * JOB_PROCESS_ID_LIST_CAPACITY),
    ]


def windows_api():
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
    handle = ctypes.c_void_p
    kernel32.CreateJobObjectW.restype = handle
    kernel32.CreateJobObjectW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p]
    kernel32.SetInformationJobObject.argtypes = [handle, ctypes.c_int, ctypes.c_void_p, ctypes.c_ulong]
    kernel32.QueryInformationJobObject.argtypes = [
        handle, ctypes.c_int, ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p]
    kernel32.OpenProcess.restype = handle
    kernel32.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
    kernel32.AssignProcessToJobObject.argtypes = [handle, handle]
    kernel32.TerminateJobObject.argtypes = [handle, ctypes.c_uint]
    kernel32.CloseHandle.argtypes = [handle]
    ntdll = ctypes.WinDLL("ntdll")  # type: ignore[attr-defined]
    ntdll.NtResumeProcess.argtypes = [handle]
    return kernel32, ntdll


def start_in_job_object(cmd: list[str], cwd: Path) -> "tuple[subprocess.Popen[str], Optional[int]]":
    """Windows adapter of start_new_session: the build starts suspended, joins a kill-on-close job
    object, then resumes, so every descendant is a job member whether or not its parent still lives."""
    kernel32, ntdll = windows_api()
    job = kernel32.CreateJobObjectW(None, None)
    if not job:
        raise OSError(f"CreateJobObjectW failed: winerror {ctypes.get_last_error()}")  # type: ignore[attr-defined]
    limits = JobExtendedLimits()
    limits.basic.limit_flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not kernel32.SetInformationJobObject(
            job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS, ctypes.byref(limits), ctypes.sizeof(limits)):
        raise OSError(f"SetInformationJobObject failed: winerror {ctypes.get_last_error()}")  # type: ignore[attr-defined]
    proc = subprocess.Popen(
        cmd, cwd=str(cwd), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1,
        creationflags=NO_WINDOW_FLAG | CREATE_SUSPENDED,
    )
    try:
        process_handle = kernel32.OpenProcess(
            PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME, False, proc.pid)
        if not process_handle:
            raise OSError(f"OpenProcess({proc.pid}) failed: winerror {ctypes.get_last_error()}")  # type: ignore[attr-defined]
        try:
            if not kernel32.AssignProcessToJobObject(job, process_handle):
                raise OSError(
                    f"AssignProcessToJobObject(pid {proc.pid}) failed: winerror {ctypes.get_last_error()}"  # type: ignore[attr-defined]
                )
            status = ntdll.NtResumeProcess(process_handle)
            if status != 0:
                raise OSError(f"NtResumeProcess(pid {proc.pid}) failed: NTSTATUS {status:#x}")
        finally:
            kernel32.CloseHandle(process_handle)
    except BaseException:
        proc.kill()
        kernel32.TerminateJobObject(job, JOB_TERMINATE_EXIT_CODE)
        kernel32.CloseHandle(job)
        raise
    return proc, job


def job_process_ids(job: int) -> set[int]:
    kernel32, _ = windows_api()
    id_list = JobProcessIdList()
    if not kernel32.QueryInformationJobObject(
            job, JOB_OBJECT_PROCESS_ID_LIST_CLASS, ctypes.byref(id_list), ctypes.sizeof(id_list), None):
        raise OSError(
            f"QueryInformationJobObject failed: expected <= {JOB_PROCESS_ID_LIST_CAPACITY} job processes, "
            f"winerror {ctypes.get_last_error()}"  # type: ignore[attr-defined]
        )
    return set(id_list.process_ids[:id_list.listed_count])


def process_tree(root_pid: int, job: Optional[int]) -> list[tuple[int, int, int, str]]:
    """Every live descendant of the build: job members on Windows, parent links on POSIX."""
    snapshot = list_processes()
    if job is not None:
        members = job_process_ids(job)
        return [entry for entry in snapshot if entry[0] in members]
    children_of: dict[int, list[tuple[int, int, int, str]]] = {}
    for entry in snapshot:
        children_of.setdefault(entry[1], []).append(entry)
    by_pid = {entry[0]: entry for entry in snapshot}
    tree = [by_pid[root_pid]] if root_pid in by_pid else []
    pending = [root_pid]
    while pending:
        for child in children_of.get(pending.pop(), []):
            tree.append(child)
            pending.append(child[0])
    return tree


def kill_process_tree(proc: "subprocess.Popen[str]", job: Optional[int]) -> None:
    """Kill the build's whole process group (POSIX) or job object (Windows). Safe to call repeatedly."""
    if job is not None:
        windows_api()[0].TerminateJobObject(job, JOB_TERMINATE_EXIT_CODE)  # no-op once the job is empty
    else:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass  # group already empty
    try:
        proc.wait(timeout=KILL_WAIT_SEC)
    except subprocess.TimeoutExpired:
        raise RuntimeError(
            f"build process {proc.pid} still alive {KILL_WAIT_SEC}s after kill of its process tree"
        )


def run_with_watchdog(cmd: list[str], cwd: Path, idle_timeout_sec: int, native_dir: Path, build_dir: Path) -> int:
    print(f"[CMD] {' '.join(cmd)}")
    print(f"[CWD] {cwd}")

    memory_limit_bytes = build_tree_memory_limit_bytes
    if memory_limit_bytes is None:
        memory_limit_bytes = default_build_tree_memory_limit_bytes()
    print(f"[INFO] Build tree memory limit: {memory_limit_bytes} bytes")

    # Own process group/session (POSIX) or job object (Windows): every exit path below kills all descendants.
    job: Optional[int] = None
    if IS_WINDOWS:
        proc, job = start_in_job_object(cmd, cwd)
    else:
        proc = subprocess.Popen(
            cmd, cwd=str(cwd), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1,
            start_new_session=True,
        )
    try:
        return watch_process(proc, job, idle_timeout_sec, native_dir, build_dir, memory_limit_bytes)
    finally:
        try:
            kill_process_tree(proc, job)
        finally:
            if job is not None:
                windows_api()[0].CloseHandle(job)  # KILL_ON_JOB_CLOSE is the backstop if the kill above raised


OUTPUT_END = object()
OUTPUT_WAIT_SEC = 1.0


def pump_output_lines(stream, output_queue: "queue.Queue") -> None:
    """Reader thread: forward every line, then OUTPUT_END when the pipe closes."""
    try:
        for line in stream:
            output_queue.put(line)
    finally:
        output_queue.put(OUTPUT_END)


def watch_process(proc: "subprocess.Popen[str]", job: Optional[int], idle_timeout_sec: int, native_dir: Path, build_dir: Path,
                  memory_limit_bytes: int) -> int:
    assert proc.stdout is not None
    last_output_time = time.time()
    last_memory_sample_time = time.monotonic()
    last_step = "(no output yet)"
    active_generator_step = ""
    recent_lines = deque(maxlen=200)

    # One reader thread on every OS (select() does not work on Windows pipes).
    output_queue: queue.Queue = queue.Queue()
    threading.Thread(target=pump_output_lines, args=(proc.stdout, output_queue), daemon=True).start()

    while True:
        if proc.poll() is not None:
            # Build exited: kill stragglers still holding the pipe open, then drain to end-of-output.
            kill_process_tree(proc, job)
            while True:
                tail = output_queue.get()
                if tail is OUTPUT_END:
                    break
                line = tail.rstrip("\n")
                if line:
                    print(line)
                    last_step = line
                    recent_lines.append(line)
            if proc.returncode != 0:
                print_known_issue_hints(list(recent_lines), last_step)
            return proc.returncode

        # Fail-fast resource bound (not readiness polling).
        if time.monotonic() - last_memory_sample_time >= MEMORY_SAMPLE_INTERVAL_SEC:
            last_memory_sample_time = time.monotonic()
            tree = process_tree(proc.pid, job)
            tree_bytes = sum(entry[2] for entry in tree)
            if tree_bytes > memory_limit_bytes:
                offenders = sorted(tree, key=lambda entry: entry[2], reverse=True)[:OFFENDING_PROCESS_REPORT_COUNT]
                print(
                    f"[ERROR] Build process tree of pid {proc.pid} exceeds its memory limit: "
                    f"expected <= {memory_limit_bytes} bytes, actual {tree_bytes} bytes "
                    f"({len(tree)} processes). Largest: "
                    + ", ".join(f"{name}[{pid}]={resident}" for pid, _, resident, name in offenders),
                    file=sys.stderr,
                )
                return MEMORY_LIMIT_EXIT_CODE

        try:
            raw_line = output_queue.get(timeout=OUTPUT_WAIT_SEC)
        except queue.Empty:
            raw_line = None
        if raw_line is OUTPUT_END:
            # Pipe closed: loop back so poll()/drain path reports the exit code.
            output_queue.put(OUTPUT_END)
            continue
        if raw_line is not None:
            line = raw_line.rstrip("\n")
            if line:
                print(line)
                last_step = line
                recent_lines.append(line)
                if "Generating Halide AOT" in line:
                    active_generator_step = line
            last_output_time = time.time()
            continue

        idle = time.time() - last_output_time
        if idle > idle_timeout_sec:
            suspected_step = active_generator_step if active_generator_step else last_step
            print(
                f"[ERROR] Build appears stuck for >{idle_timeout_sec}s at step:\n"
                f"        {suspected_step}\n"
                "        Please check build dependencies/custom commands in CMakeLists.txt "
                "(OUTPUT/DEPENDS/target wiring).",
                file=sys.stderr,
            )
            # W5-6 / TD-25: dump last 20 lines for easier diagnosis
            recent_snapshot = list(recent_lines)[-20:]
            if recent_snapshot:
                print(
                    f"[ERROR] Last {len(recent_snapshot)} output lines before timeout:",
                    file=sys.stderr,
                )
                for dump_line in recent_snapshot:
                    print(f"  | {dump_line}", file=sys.stderr)
            print_dependency_hints(native_dir, build_dir, suspected_step)
            print_known_issue_hints(list(recent_lines), suspected_step)
            return IDLE_TIMEOUT_EXIT_CODE


def default_vcpkg_triplet() -> Optional[str]:
    """Best-effort triplet matching the CI vcpkg build matrix. Returns None
    when it cannot be determined confidently (caller must then require
    CEYX_VCPKG_PREFIX instead of guessing)."""
    import platform as _platform

    if sys.platform == "darwin":
        return "arm64-osx-heif" if _platform.machine() == "arm64" else "x64-osx-heif"
    if sys.platform.startswith("linux"):
        return "x64-linux-heif" if _platform.machine() in ("x86_64", "AMD64") else None
    return None


def vcpkg_bootstrap_hint(triplet: str, install_root: Path) -> str:
    return (
        "        git clone https://github.com/microsoft/vcpkg.git <vcpkg-clone-dir>\n"
        "        git -C <vcpkg-clone-dir> checkout 93ad765c7b66ab9ce97469ec23a90b15c3a14ee5\n"
        "        <vcpkg-clone-dir>/bootstrap-vcpkg.sh -disableMetrics\n"
        f"        <vcpkg-clone-dir>/vcpkg install --x-manifest-root=native/vcpkg "
        f"--x-install-root={install_root} --triplet={triplet} --x-no-default-features"
    )


def resolve_vcpkg_prefix_cmake_arg(native_dir: Path) -> Optional[list[str]]:
    """Return the -DCMAKE_PREFIX_PATH=<prefix> cmake arg for the desktop
    build's vcpkg-provided dependencies (e.g. libwebp), or None (after
    printing an actionable error) when no valid prefix can be located.

    Contract (relayed from impl-d5-opus, D5): consumption is via the CMake
    cache variable CMAKE_PREFIX_PATH set to the per-triplet installed prefix
    (<install-root>/<triplet>, the directory containing include/ and lib/) --
    never the vcpkg toolchain file.

    Lookup order: CEYX_VCPKG_PREFIX env var, then the gitignored default
    native/vcpkg-installed/<triplet>. Never auto-bootstraps vcpkg -- locating
    is all this does; acquisition is an explicit developer step.
    """
    prefix = os.environ.get("CEYX_VCPKG_PREFIX")
    source = "CEYX_VCPKG_PREFIX"
    if not prefix:
        triplet = default_vcpkg_triplet()
        install_root = native_dir / "vcpkg-installed"
        if triplet is not None:
            candidate = install_root / triplet
            if (candidate / "share" / "WebP" / "WebPConfig.cmake").exists():
                return [f"-DCMAKE_PREFIX_PATH={candidate}"]
        print(
            "[ERROR] No vcpkg install found for the desktop build.\n"
            "        Neither CEYX_VCPKG_PREFIX is set nor is the default path "
            f"present ({install_root}/<triplet>).\n"
            + (
                f"        Detected triplet: {triplet}. Bootstrap vcpkg:\n"
                + vcpkg_bootstrap_hint(triplet, install_root)
                if triplet is not None
                else "        Could not confidently determine a triplet for this "
                "platform/arch -- set CEYX_VCPKG_PREFIX explicitly to the "
                "per-triplet install prefix instead of relying on the default."
            ),
            file=sys.stderr,
        )
        return None
    prefix_path = Path(prefix)
    marker = prefix_path / "share" / "WebP" / "WebPConfig.cmake"
    if not marker.exists():
        print(
            f"[ERROR] {source}={prefix} does not look like a vcpkg "
            f"triplet install prefix (missing {marker}).\n"
            "        Point it at the per-triplet install directory containing "
            "include/ and lib/, e.g. <install-root>/<triplet>.",
            file=sys.stderr,
        )
        return None
    return [f"-DCMAKE_PREFIX_PATH={prefix}"]


def repo_root_from_native_dir(native_dir: Path) -> Path:
    # Post-restructure layout: <repo>/native/ and <repo>/app/ are siblings.
    return native_dir.parent


def app_dir_from_native_dir(native_dir: Path) -> Path:
    return repo_root_from_native_dir(native_dir) / "app"


def dylib_from_native_dir(native_dir: Path) -> Path:
    # Derived from native_dir directly, NOT via app_dir.
    return native_dir / "build" / "libdng_decoder_native.dylib"


def configuration_for_mode(mode: str) -> str:
    return {
        "debug": "Debug",
        "profile": "Profile",
        "release": "Release",
    }[mode]


def embed_macos_dylib(native_dir: Path, app_bundle: Optional[Path] = None) -> int:
    native_dylib = dylib_from_native_dir(native_dir)
    if not native_dylib.exists():
        print(f"[ERROR] Missing native dylib: {native_dylib}", file=sys.stderr)
        return 1

    if app_bundle is not None:
        frameworks_dir = app_bundle / "Contents" / "Frameworks"
    else:
        target_build_dir = os.environ.get("TARGET_BUILD_DIR")
        frameworks_folder_path = os.environ.get("FRAMEWORKS_FOLDER_PATH")
        if not target_build_dir or not frameworks_folder_path:
            print(
                "[ERROR] Could not determine app Frameworks directory. "
                "Run from Xcode/Flutter or pass --app-bundle.",
                file=sys.stderr,
            )
            return 2
        frameworks_dir = Path(target_build_dir) / frameworks_folder_path

    frameworks_dir.mkdir(parents=True, exist_ok=True)
    dest = frameworks_dir / "libdng_decoder_native.dylib"
    shutil.copy2(native_dylib, dest)
    code = subprocess.run(["codesign", "--force", "--sign", "-", str(dest)], creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).returncode
    if code != 0:
        return code
    print(f"[OK] Embedded native dylib: {dest}")
    return 0


def publish_macos_dist(app_dir: Path, native_dir: Path, mode: str) -> int:
    config = configuration_for_mode(mode)
    app_source = app_dir / "build" / "macos" / "Build" / "Products" / config / "ceyx_example.app"
    native_dylib = dylib_from_native_dir(native_dir)
    if not app_source.exists():
        print(f"[ERROR] Missing Flutter app bundle: {app_source}", file=sys.stderr)
        return 1
    if not native_dylib.exists():
        print(f"[ERROR] Missing native dylib: {native_dylib}", file=sys.stderr)
        return 1

    dist_dir = app_dir / "dist"
    dist_app = dist_dir / "ceyx_example.app"
    dist_dir.mkdir(parents=True, exist_ok=True)

    shutil.copy2(native_dylib, dist_dir / "libdng_decoder_native.dylib")
    if dist_app.exists():
        shutil.rmtree(dist_app)
    shutil.copytree(app_source, dist_app, symlinks=True)
    print("[OK] macOS artifacts published")
    print(f"  App:   {dist_app}")
    print(f"  Dylib: {dist_dir / 'libdng_decoder_native.dylib'}")
    print(f"  Cache: {app_source}")
    return 0


def strip_android_so(ndk_path: Path, so_path: Path) -> int:
    """Strip the built Android shared library via the NDK's llvm-strip.

    No prior artifact convention exists for keeping an unstripped copy
    alongside the publish output, so this strips in place and does not
    invent a new layout.
    """
    strip_candidates = sorted(ndk_path.glob("toolchains/llvm/prebuilt/*/bin/llvm-strip"))
    if not strip_candidates:
        print(
            f"[WARN] llvm-strip not found under {ndk_path}/toolchains/llvm/prebuilt/*/bin; "
            "skipping strip.",
            file=sys.stderr,
        )
        return 0
    llvm_strip = strip_candidates[0]
    print(f"[INFO] Stripping {so_path} with {llvm_strip}")
    result = subprocess.run([str(llvm_strip), "--strip-unneeded", str(so_path)], creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    if result.returncode != 0:
        print(f"[ERROR] llvm-strip failed on {so_path}", file=sys.stderr)
    return result.returncode


def latest_file(paths: list[Path]) -> Optional[Path]:
    existing = [path for path in paths if path.exists()]
    if not existing:
        return None
    return max(existing, key=lambda path: path.stat().st_mtime)


def publish_android_dist(app_dir: Path, mode: str) -> int:
    mode_dir = "debug" if mode == "debug" else mode
    candidates = [
        app_dir / "build" / "app" / "outputs" / "flutter-apk" / f"app-{mode}.apk",
        app_dir / "build" / "app" / "outputs" / "apk" / mode_dir / f"app-{mode}.apk",
        app_dir / "build" / "app" / "outputs" / "apk" / mode_dir / "app.apk",
    ]
    apk_source = latest_file(candidates)
    if apk_source is None:
        print("[ERROR] Missing Android APK. Checked:", file=sys.stderr)
        for path in candidates:
            print(f"        {path}", file=sys.stderr)
        return 1

    dest = app_dir / "dist" / "ceyx_example.apk"
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(apk_source, dest)
    print("[OK] Android artifact published")
    print(f"  APK:   {dest}")
    print(f"  Cache: {apk_source}")
    return 0


def publish_web_dist(app_dir: Path) -> int:
    web_source = app_dir / "build" / "web"
    if not web_source.exists():
        print(f"[ERROR] Missing web build: {web_source}", file=sys.stderr)
        return 1

    web_dest = app_dir / "dist" / "web"
    if web_dest.exists():
        shutil.rmtree(web_dest)
    web_dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(web_source, web_dest, symlinks=True)
    print("[OK] Web artifact published")
    print(f"  Web:   {web_dest}")
    print(f"  Cache: {web_source}")
    return 0


# One entry per shipped Android ABI: the Halide architecture token for the
# Vulkan AOT target, and the Stage 1 (host generators + AOT kernels) and
# Stage 2 (NDK cross-compile) build directory names under native/build-android.
# Every ABI runs the same two-stage pipeline with the same Vulkan feature set;
# each ABI gets its own Stage 1 directory because the AOT kernels are compiled
# for the target architecture. arm64-v8a keeps its historical directory names,
# which other tools read (android_device_gates.py, run_decode_matrix.py,
# app/android/app/build.gradle.kts).
ANDROID_ABI_LAYOUT = {
    "arm64-v8a": {
        "halide_architecture": "arm-64",
        "host_generators_directory": "host-generators",
        "cross_directory": "android-arm64",
    },
    "x86_64": {
        "halide_architecture": "x86-64",
        "host_generators_directory": "host-generators-x86_64",
        "cross_directory": "android-x86_64",
    },
}
ANDROID_VULKAN_AOT_FEATURES = "android-vulkan-vk_int8-vk_int16-vk_int64-vk_float16-no_asserts"


def build_android(args, native_dir: Path, cores: int) -> int:
    abi_layout = ANDROID_ABI_LAYOUT[args.android_abi]
    android_build_dir = (native_dir / "build-android").resolve()
    host_gen_dir = (android_build_dir / abi_layout["host_generators_directory"]).resolve()
    aot_dir = host_gen_dir / "halide_generated"

    aot_target = f"{abi_layout['halide_architecture']}-{ANDROID_VULKAN_AOT_FEATURES}"

    # --- Stage 1: Host generators + AOT ---
    print("[INFO] === Stage 1: Host generators + AOT ===")
    if not args.skip_configure:
        stage1_configure = [
            "cmake", "-S", str(native_dir), "-B", str(host_gen_dir),
            "-DDNG_HOST_GENERATORS_ONLY=ON",
            f"-DDNG_AOT_TARGET_OVERRIDE={aot_target}",
            # Perf fix (2026-07-04): explicit Release even though CMakeLists.txt
            # now defaults to it, so this stays correct if the cache already
            # pinned a different CMAKE_BUILD_TYPE from a prior configure.
            "-DCMAKE_BUILD_TYPE=Release",
            *args.cmake_arg,
        ]
        code = run_with_watchdog(stage1_configure, cwd=native_dir.parent,
                                  idle_timeout_sec=args.idle_timeout_sec,
                                  native_dir=native_dir, build_dir=host_gen_dir)
        if code != 0:
            return code

    stage1_build = [
        "cmake", "--build", str(host_gen_dir), f"-j{cores}",
    ]
    code = run_with_watchdog(stage1_build, cwd=native_dir.parent,
                              idle_timeout_sec=args.idle_timeout_sec,
                              native_dir=native_dir, build_dir=host_gen_dir)
    if code != 0:
        return code

    # Verify AOT artifacts
    expected_aot = [
        # dng_pipeline.a/.h dropped: that kernel was retired 2026-07-02 (4ec5664).
        "halide_runtime.o",  # runtime object; stage 2 adds the Vulkan fork
        "dng_cfa_demosaic.a", "dng_cfa_demosaic.h",
        "dng_cfa_demosaic_period2.a", "dng_cfa_demosaic_period2.h",
        "dng_demosaic_warp.a", "dng_demosaic_warp.h",
        "rectilinear_warp.a", "rectilinear_warp.h",
        "rectilinear_warp_p1.a", "rectilinear_warp_p1.h",
        "rectilinear_warp_r255.a", "rectilinear_warp_r255.h",
        "rectilinear_warp_p1_r255.a", "rectilinear_warp_p1_r255.h",
        "rectilinear_warp_f32.a", "rectilinear_warp_f32.h",
        "rectilinear_warp_p1_f32.a", "rectilinear_warp_p1_f32.h",
        "dng_render_stage4_split.a", "dng_render_stage4_split.h",
    ]
    missing = [f for f in expected_aot if not (aot_dir / f).exists()]
    if missing:
        print(f"[ERROR] Missing AOT artifacts after Stage 1:", file=sys.stderr)
        for m in missing:
            print(f"  {aot_dir / m}", file=sys.stderr)
        return 1
    print(f"[OK] Stage 1 complete: {len(expected_aot)} AOT artifacts verified in {aot_dir}")

    if args.skip_stage2:
        print("[INFO] --skip-stage2: skipping NDK cross-compile")
        return 0

    # --- Stage 2: NDK cross-compile (NDK required from here) ---
    ndk_home = args.android_ndk or os.environ.get("ANDROID_NDK_HOME")
    if not ndk_home:
        print("[ERROR] ANDROID_NDK_HOME not set and --android-ndk not provided.", file=sys.stderr)
        print("[HINT] Set ANDROID_NDK_HOME or pass --android-ndk /path/to/ndk", file=sys.stderr)
        return 1
    ndk_path = Path(ndk_home)
    if not ndk_path.exists():
        print(f"[ERROR] NDK path does not exist: {ndk_path}", file=sys.stderr)
        return 1
    import pinned_ndk
    try:
        pinned_ndk.resolve(str(ndk_path))
    except RuntimeError as error:
        print(f"[ERROR] {error}", file=sys.stderr)
        return 1
    toolchain_file = ndk_path / "build" / "cmake" / "android.toolchain.cmake"
    if not toolchain_file.exists():
        print(f"[ERROR] NDK toolchain not found: {toolchain_file}", file=sys.stderr)
        return 1
    cross_dir = (android_build_dir / abi_layout["cross_directory"]).resolve()

    print("[INFO] === Stage 2: NDK cross-compile ===")
    if not args.skip_configure:
        stage2_configure = [
            "cmake", "-S", str(native_dir), "-B", str(cross_dir),
            f"-DCMAKE_TOOLCHAIN_FILE={toolchain_file}",
            f"-DANDROID_ABI={args.android_abi}",
            f"-DANDROID_PLATFORM={args.android_platform}",
            "-DDNG_CROSS_BUILD=ON",
            f"-DDNG_PREBUILT_AOT_DIR={aot_dir}",
            # Perf fix (2026-07-04): explicit Release even though CMakeLists.txt
            # now defaults to it, so this stays correct if the cache already
            # pinned a different CMAKE_BUILD_TYPE from a prior configure.
            "-DCMAKE_BUILD_TYPE=Release",
            *args.cmake_arg,
        ]
        code = run_with_watchdog(stage2_configure, cwd=native_dir.parent,
                                  idle_timeout_sec=args.idle_timeout_sec,
                                  native_dir=native_dir, build_dir=cross_dir)
        if code != 0:
            return code

    target = args.target
    stage2_build = [
        "cmake", "--build", str(cross_dir),
        "--target", target, f"-j{cores}",
    ]
    code = run_with_watchdog(stage2_build, cwd=native_dir.parent,
                              idle_timeout_sec=args.idle_timeout_sec,
                              native_dir=native_dir, build_dir=cross_dir)
    if code != 0:
        return code

    # Verify output. Android Stage 2 can build either shared libraries or
    # executable smoke-test targets such as test_decode_android.
    target_path = cross_dir / target
    so_path = cross_dir / f"lib{target}.so"
    if target_path.exists():
        print(f"[OK] Stage 2 complete: {target_path}")
    elif so_path.exists():
        print(f"[OK] Stage 2 complete: {so_path}")
        strip_code = strip_android_so(ndk_path, so_path)
        if strip_code != 0:
            return strip_code
    else:
        print(
            f"[WARN] Expected {target_path} or {so_path} not found; check build output.",
            file=sys.stderr,
        )

    return 0


def main() -> int:
    argv = sys.argv[1:]
    target_was_explicit = any(
        arg == "--target" or arg.startswith("--target=") for arg in argv
    )
    parser = argparse.ArgumentParser(
        description="Build native targets with max cores and a no-output watchdog."
    )
    parser.add_argument(
        "--native-dir",
        default="native",
        help="Path to native project root (default: native)",
    )
    parser.add_argument(
        "--build-dir",
        default="build",
        help="Build directory relative to --native-dir, or absolute path (default: build)",
    )
    parser.add_argument(
        "--target",
        default="dng_decoder_native",
        help=(
            "Build target (default: dng_decoder_native). When --target is "
            "omitted, this script also builds and publishes the macOS app and "
            "Android APK by default."
        ),
    )
    parser.add_argument(
        "--idle-timeout-sec",
        type=int,
        default=60,
        help="Fail if no build output appears for this many seconds (default: 60)",
    )
    parser.add_argument(
        "--build-tree-memory-limit-gib",
        type=float,
        default=None,
        help=(
            "Kill the build and all its descendants when their summed resident memory "
            f"exceeds this many GiB (default: {BUILD_TREE_MEMORY_FRACTION_OF_PHYSICAL_RAM * 100:.0f}%% of physical RAM)"
        ),
    )
    parser.add_argument(
        "--skip-configure",
        action="store_true",
        help="Skip cmake configure step",
    )
    parser.add_argument(
        "--cmake-arg",
        action="append",
        default=[],
        help="Extra argument passed to cmake configure step; repeatable",
    )
    parser.add_argument(
        "--build-macos-app",
        action="store_true",
        help="After native build, run flutter build macos and publish shallow dist artifacts.",
    )
    parser.add_argument(
        "--no-build-macos-app",
        action="store_true",
        help="Disable the default macOS app build when --target is omitted.",
    )
    parser.add_argument(
        "--build-android-app",
        action="store_true",
        help="After native build, run flutter build apk and publish dist/ceyx_example.apk.",
    )
    parser.add_argument(
        "--no-build-android-app",
        action="store_true",
        help="Disable the default Android APK build when --target is omitted.",
    )
    parser.add_argument(
        "--build-web-app",
        action="store_true",
        help="Run flutter build web and publish dist/web.",
    )
    parser.add_argument(
        "--macos-mode",
        choices=["debug", "profile", "release"],
        default="debug",
        help="macOS app build mode used with --build-macos-app (default: debug).",
    )
    parser.add_argument(
        "--android-mode",
        choices=["debug", "profile", "release"],
        default="debug",
        help="Android APK build mode used with --build-android-app (default: debug).",
    )
    parser.add_argument(
        "--flutter-bin",
        default="flutter",
        help="Flutter executable used for app builds (default: flutter).",
    )
    parser.add_argument(
        "--embed-macos-dylib-only",
        action="store_true",
        help="Only embed native dylib into the current Xcode app bundle, then exit.",
    )
    parser.add_argument(
        "--app-bundle",
        default=None,
        help="Explicit .app path for --embed-macos-dylib-only.",
    )
    parser.add_argument(
        "--publish-macos-dist-only",
        action="store_true",
        help="Only publish existing macOS app/dylib artifacts to dist, then exit.",
    )
    parser.add_argument(
        "--publish-android-dist-only",
        action="store_true",
        help="Only publish an existing Android APK artifact to dist, then exit.",
    )
    parser.add_argument(
        "--publish-web-dist-only",
        action="store_true",
        help="Only publish an existing web artifact to dist, then exit.",
    )
    parser.add_argument(
        "--platform",
        choices=["host", "android"],
        default="host",
        help="Target platform. 'android' triggers two-stage cross-compile (default: host).",
    )
    parser.add_argument(
        "--android-ndk",
        default=None,
        help="Android NDK root (default: $ANDROID_NDK_HOME env var).",
    )
    parser.add_argument(
        "--android-abi",
        choices=sorted(ANDROID_ABI_LAYOUT),
        default="arm64-v8a",
        help="Android ABI (default: arm64-v8a).",
    )
    parser.add_argument(
        "--android-platform",
        default="android-29",
        help="Android platform level (default: android-29, the minSdk floor).",
    )
    parser.add_argument(
        "--skip-stage2",
        action="store_true",
        help="(Android only) Only run Stage 1 (host generators + AOT), skip NDK cross-compile.",
    )
    args = parser.parse_args()
    if args.build_tree_memory_limit_gib is not None:
        global build_tree_memory_limit_bytes
        build_tree_memory_limit_bytes = int(args.build_tree_memory_limit_gib * 1024 ** 3)

    native_dir = Path(args.native_dir).resolve()
    if not native_dir.exists():
        print(f"[ERROR] native dir not found: {native_dir}", file=sys.stderr)
        return 2
    try:
        worktree_outputs.ensure_worktree_output_links(native_dir.parent)
    except worktree_outputs.WorktreeOutputError as error:
        print(f"[ERROR] {error}", file=sys.stderr)
        return 2
    app_dir = app_dir_from_native_dir(native_dir)

    if args.embed_macos_dylib_only:
        app_bundle = Path(args.app_bundle).resolve() if args.app_bundle else None
        return embed_macos_dylib(native_dir, app_bundle)

    if args.publish_macos_dist_only:
        return publish_macos_dist(app_dir, native_dir, args.macos_mode)
    if args.publish_android_dist_only:
        return publish_android_dist(app_dir, args.android_mode)
    if args.publish_web_dist_only:
        return publish_web_dist(app_dir)

    default_product_build = not target_was_explicit and not args.build_web_app
    build_macos_app = args.build_macos_app or (
        default_product_build and not args.no_build_macos_app
    )
    build_android_app = args.build_android_app or (
        default_product_build and not args.no_build_android_app
    )

    build_dir = Path(args.build_dir)
    if not build_dir.is_absolute():
        build_dir = (native_dir / build_dir).resolve()

    memory_limit_bytes = build_tree_memory_limit_bytes
    if memory_limit_bytes is None:
        memory_limit_bytes = default_build_tree_memory_limit_bytes()
    cores = build_job_count(os.cpu_count() or 1, memory_limit_bytes)
    print(f"[INFO] Using {cores} build jobs ({os.cpu_count()} cores, memory limit {memory_limit_bytes} bytes)")
    print(f"[INFO] Idle timeout: {args.idle_timeout_sec}s")
    print(f"[INFO] Target: {args.target}")
    if args.cmake_arg:
        print(f"[INFO] Extra cmake args: {args.cmake_arg}")

    if args.platform == "android":
        return build_android(args, native_dir, cores)

    native_needed = args.target != "none" and not args.build_web_app
    flutter_idle_timeout_sec = max(args.idle_timeout_sec, 300)
    if native_needed and not args.skip_configure:
        # R2.5-T6 (R1 parking item): a tree that is already configured (a prior
        # successful cmake generation left CMakeCache.txt behind) must not
        # HARD-FAIL on a missing vcpkg install it does not actually need --
        # re-running `cmake -S -B` there is a cheap re-generation check, not a
        # fresh configure. That softening is preserved below: an unresolvable
        # prefix is fatal only when there is no cache.
        #
        # 2026-09-12 CI fix: what R2.5-T6 must NOT do is *drop* the resolved
        # -DCMAKE_PREFIX_PATH whenever a cache exists. CMake does persist the
        # variable, but a CMakeCache.txt restored from an actions/cache entry
        # was not necessarily written by a run that had the prefix, and a cache
        # that lacks it lets find_package(WebP CONFIG) fall through to whatever
        # else is on the system (on the macOS x86_64 leg: Homebrew's arm64
        # webp, producing an x86_64 link failure). Re-supplying the arg on an
        # already-configured tree is a no-op, so it is always passed when a
        # prefix resolves.
        cmake_cache_exists = (build_dir / "CMakeCache.txt").exists()
        resolved_vcpkg_prefix_arg = resolve_vcpkg_prefix_cmake_arg(native_dir)
        if resolved_vcpkg_prefix_arg is None:
            if not cmake_cache_exists:
                return 1
            # Cached tree, no resolvable prefix: proceed and let the cmake
            # command below fail on its own if the cache is genuinely stale.
            # The resolver already printed its [ERROR] block; say plainly that
            # it is not fatal here, so the log does not read as a failure.
            print(
                "[INFO] The vcpkg-prefix error above is NOT fatal: "
                f"{build_dir}/CMakeCache.txt exists, so this is a "
                "re-generation check and CMake reuses the cached "
                "CMAKE_PREFIX_PATH.",
                file=sys.stderr,
            )
            vcpkg_prefix_arg: list[str] = []
        else:
            vcpkg_prefix_arg = resolved_vcpkg_prefix_arg
        # Perf fix (2026-07-04): explicit Release even though CMakeLists.txt now
        # defaults to it, so this stays correct if the cache already pinned a
        # different CMAKE_BUILD_TYPE from a prior configure.
        configure_cmd = [
            "cmake", "-S", str(native_dir), "-B", str(build_dir),
            "-DCMAKE_BUILD_TYPE=Release",
            *vcpkg_prefix_arg,
            *args.cmake_arg,
        ]
        code = run_with_watchdog(
            configure_cmd,
            cwd=native_dir.parent,
            idle_timeout_sec=args.idle_timeout_sec,
            native_dir=native_dir,
            build_dir=build_dir,
        )
        if code != 0:
            return code

    if native_needed:
        build_cmd = [
            "cmake",
            "--build",
            str(build_dir),
            "--target",
            args.target,
            f"-j{cores}",
        ]
        code = run_with_watchdog(
            build_cmd,
            cwd=native_dir.parent,
            idle_timeout_sec=args.idle_timeout_sec,
            native_dir=native_dir,
            build_dir=build_dir,
        )
        if code != 0:
            return code

    if build_macos_app:
        flutter_cmd = [args.flutter_bin, "build", "macos", f"--{args.macos_mode}"]
        code = run_with_watchdog(
            flutter_cmd,
            cwd=app_dir,
            idle_timeout_sec=flutter_idle_timeout_sec,
            native_dir=native_dir,
            build_dir=build_dir,
        )
        if code != 0:
            return code
        config = configuration_for_mode(args.macos_mode)
        app_bundle = app_dir / "build" / "macos" / "Build" / "Products" / config / "ceyx_example.app"
        code = embed_macos_dylib(native_dir, app_bundle)
        if code != 0:
            return code
        code = subprocess.run(["codesign", "--force", "--deep", "--sign", "-", str(app_bundle)], creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).returncode
        if code != 0:
            return code
        code = publish_macos_dist(app_dir, native_dir, args.macos_mode)
        if code != 0:
            return code

    if build_android_app:
        flutter_cmd = [args.flutter_bin, "build", "apk", f"--{args.android_mode}"]
        code = run_with_watchdog(
            flutter_cmd,
            cwd=app_dir,
            idle_timeout_sec=flutter_idle_timeout_sec,
            native_dir=native_dir,
            build_dir=build_dir,
        )
        if code != 0:
            return code
        code = publish_android_dist(app_dir, args.android_mode)
        if code != 0:
            return code

    if args.build_web_app:
        flutter_cmd = [args.flutter_bin, "build", "web"]
        code = run_with_watchdog(
            flutter_cmd,
            cwd=app_dir,
            idle_timeout_sec=flutter_idle_timeout_sec,
            native_dir=native_dir,
            build_dir=build_dir,
        )
        if code != 0:
            return code
        return publish_web_dist(app_dir)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
