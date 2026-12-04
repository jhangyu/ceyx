"""Windows per-runner toolchain locate/verify checks (WI-24, pyci
python-ization campaign).

Two unrelated single-purpose steps, transcribed verbatim from
windows_build.yml's own body text (ae56dc82): locating clang-cl on PATH (or
its LLVM/bin fallback), and verifying the Vulkan SDK's import library is
present. Deliberately NOT part of zlib_build.py -- R12/P-10's lesson
(a module whose behaviour cannot be predicted from its name is the exact
defect this campaign keeps deleting) applies just as much to a Windows
grab-bag module as it did to the original stage.py.
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import sys
import tarfile
from pathlib import Path

from deps.fetch import FetchError, fetch_tarball

from . import report, run

# MSVC 14.52's STL (VS 18) rejects older Clang with yvals_core.h
# "error STL1000: Unexpected compiler version, expected Clang 22 or newer".
# The windows-latest image shipped clang-cl 20.1.8 (CI run 47367798125).
CLANG_CL_MIN_MAJOR = 22

# Newest LLVM release on github.com/llvm/llvm-project at pin time (dev tool,
# newest-from-registry rule). Same provisioning on both Windows arch legs;
# only the asset differs per host machine. SHA-256 = the release's own
# asset digest.
LLVM_VERSION = "23.1.7"
_LLVM_ASSETS = {
    "AMD64": ("x86_64-pc-windows-msvc",
              "525654af41500b4ead89a02f1657d23fc1351ffb3950a936155fd19bf77c5322"),
    "ARM64": ("aarch64-pc-windows-msvc",
              "2e4f02678e1c895e9fcc86b2da544fb35b3622d8b2dc46a591b54980ed462d7b"),
}
# tarfile reads zstd from Python 3.14 on (compression.zstd).
_ZSTD_TARFILE_MIN_PYTHON = (3, 14)

_FALLBACK_CLANG_CL = "/c/Program Files/LLVM/bin/clang-cl.exe"
# Emitted VERBATIM into $GITHUB_PATH on the fallback branch. Inside the
# original shell's double-quoted `echo "C:\\Program Files\\LLVM\\bin"`,
# `\\` collapses to a single backslash under bash's own quoting rules, so
# the line actually written to disk is a single-backslash Windows path --
# not the doubled form the shell SOURCE reads as.
_FALLBACK_PATH_EXPORT = "C:\\Program Files\\LLVM\\bin"


def locate_clang_cl(github_path: str | None = None) -> int:
    """Replaces windows_build.yml:119-132.

    Returns the RC of `clang-cl --version` when that fails, 1 if clang-cl
    could not be located at all by either PATH lookup or the LLVM/bin
    fallback, 1 if its major version is below CLANG_CL_MIN_MAJOR, else 0."""
    clang_cl = shutil.which("clang-cl")
    if not clang_cl:
        if os.access(_FALLBACK_CLANG_CL, os.X_OK):
            clang_cl = _FALLBACK_CLANG_CL
            # Refuse a silent no-op export rather than swallow it, same
            # discipline as report.github_env_append's own refusal for an
            # empty/missing $GITHUB_ENV path -- in real CI this argument is
            # always populated by the platform, so this branch is a
            # caller-configuration guard, not a behaviour the pre-migration
            # shell could ever exercise (it always had a real $GITHUB_PATH).
            if not github_path:
                report.error(
                    "locate_clang_cl: clang-cl found only via the LLVM/bin fallback but "
                    "no github_path was given to append it to PATH."
                )
                return 1
            with open(github_path, "a", encoding="utf-8") as fh:
                fh.write(_FALLBACK_PATH_EXPORT + "\n")
        else:
            report.error(
                "clang-cl not found on the runner. native/cmake/pipeline.cmake requires "
                "it (cl.exe has no -ffp-contract=off equivalent)."
            )
            return 1
    report.plain(f"clang-cl: {clang_cl}")
    result = run.run([clang_cl, "--version"])
    if result.stdout:
        report.plain(result.stdout.rstrip("\n"))
    if result.stderr:
        report.plain(result.stderr.rstrip("\n"))
    if result.returncode != 0:
        return result.returncode
    match = re.search(r"clang version (\d+)\.", result.stdout)
    if not match:
        report.error(f"locate_clang_cl: no 'clang version N.' line in {clang_cl} --version output.")
        return 1
    major = int(match.group(1))
    if major < CLANG_CL_MIN_MAJOR:
        report.error(
            f"clang-cl at {clang_cl} is major version {major}, expected >= {CLANG_CL_MIN_MAJOR} "
            f"(MSVC 14.52 STL error STL1000). Run `ci.py provision llvm` before this step."
        )
        return 1
    return 0


def install_llvm(runner_temp: str, github_path: str) -> int:
    """Download the pinned LLVM release for this host machine, verify its
    SHA-256, extract it under <runner_temp>/llvm and prepend its bin/ to
    $GITHUB_PATH so the next step's clang-cl is this one."""
    machine = platform.machine().upper()
    if machine not in _LLVM_ASSETS:
        report.error(f"install_llvm: no pinned LLVM asset for machine {machine!r}, expected one of {sorted(_LLVM_ASSETS)}.")
        return 1
    if sys.version_info < _ZSTD_TARFILE_MIN_PYTHON:
        report.error(f"install_llvm: Python {sys.version.split()[0]} cannot read .tar.zst, expected >= 3.14.")
        return 1
    triple, sha256 = _LLVM_ASSETS[machine]
    name = f"clang+llvm-{LLVM_VERSION}-{triple}"
    url = f"https://github.com/llvm/llvm-project/releases/download/llvmorg-{LLVM_VERSION}/{name}.tar.zst"
    root = Path(runner_temp) / "llvm"
    archive = root / f"{name}.tar.zst"
    report.plain(f"LLVM {LLVM_VERSION} ({machine}): {url}")
    try:
        fetch_tarball(url, sha256, archive)
    except FetchError as exc:
        report.error(str(exc))
        return 1
    # LLVM's release .tar.zst is compressed with a long window; the decoder's
    # default limit rejects it ("Frame requires too much memory for decoding").
    from compression.zstd import DecompressionParameter
    window_log_max = DecompressionParameter.window_log_max
    with tarfile.open(archive, "r:zst", options={window_log_max: window_log_max.bounds()[1]}) as tar:
        tar.extractall(root, filter="data")
    archive.unlink()
    bin_dir = root / name / "bin"
    if not (bin_dir / "clang-cl.exe").is_file():
        report.error(f"install_llvm: {bin_dir / 'clang-cl.exe'} missing after extracting {name}.tar.zst.")
        return 1
    with open(github_path, "a", encoding="utf-8") as fh:
        fh.write(str(bin_dir) + "\n")
    report.plain(f"LLVM bin prepended to PATH: {bin_dir}")
    return 0


def verify_vulkan_lib(vulkan_sdk: str = "") -> int:
    """Replaces windows_build.yml:208-217.

    Returns 1 (matching the shell's explicit `exit 1`) if vulkan-1.lib is
    missing under `<vulkan_sdk>/Lib`, else the RC of the final `ls -la`
    (matching the shell body's no-`set -e` "exit status of the last
    command" behaviour)."""
    report.plain(f"VULKAN_SDK={vulkan_sdk or '<unset>'}")
    lib_dir = f"{vulkan_sdk}/Lib"
    lib_path = Path(lib_dir) / "vulkan-1.lib"
    if not lib_path.is_file():
        report.error(
            "vulkan-1.lib missing under VULKAN_SDK; cmake/ffi.cmake's WIN32 branch "
            "would fail configure."
        )
        # PORTED AS-IS: the shell's `ls -la ... || true` swallows a failing
        # listing (e.g. the Lib dir itself missing) -- it never gates the
        # return code, which is the explicit `exit 1` right after it.
        ls_result = run.run(["ls", "-la", lib_dir])
        if ls_result.stdout:
            report.plain(ls_result.stdout.rstrip("\n"))
        return 1
    ls_result = run.run(["ls", "-la", str(lib_path)])
    if ls_result.stdout:
        report.plain(ls_result.stdout.rstrip("\n"))
    return ls_result.returncode


# --- windows-arm64 leg (2026-09-30, contract armci-contract.md R-9) --------

_VSWHERE = "C:/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"


def assert_vs_component(component: str, out_path: str = "vswhere_component.txt") -> int:
    """Hard-assert a Visual Studio component is installed (vswhere -requires).

    The windows-11-arm image publishes no VS component list, so the ARM64 VC
    tools are asserted up front rather than surfacing later as a link error
    naming something else. Output goes to a FILE and is read back (no pipe);
    an EMPTY answer is a failure, and the full instance listing is printed
    for diagnosis."""
    rc = run.run_to_file(
        [_VSWHERE, "-products", "*", "-requires", component, "-property", "installationPath"],
        out_path,
    ).returncode
    text = Path(out_path).read_text(errors="replace").strip() if Path(out_path).is_file() else ""
    report.marker("VSWHERE_RC", rc)
    report.plain(f"vswhere -requires {component}: {text or '<empty>'}")
    if rc != 0 or not text:
        report.error(f"no Visual Studio instance provides {component} on this runner.")
        listing = run.run([_VSWHERE, "-products", "*", "-all", "-format", "text"])
        report.plain((listing.stdout + listing.stderr).rstrip("\n"))
        return 1
    return 0


# The generator host triple on windows-11-arm. Halide v22.1.0 publishes no
# Windows-arm64 HOST dist (halide-bin wheels: win_amd64 only for Windows),
# so stage 1 builds x86_64 generators (against the win_amd64 Halide dist)
# that run under Windows-on-ARM x64 emulation. clang-cl on that image is the
# native arm64 LLVM, hence the explicit --target. Passed through CFLAGS/
# CXXFLAGS, which CMake folds into CMAKE_<LANG>_FLAGS together with its MSVC
# defaults (/DWIN32 /D_WINDOWS /EHsc /GR); a -DCMAKE_CXX_FLAGS on the command
# line would REPLACE those defaults (pitfall N16).
_STAGE1_HOST_TARGET = "--target=x86_64-pc-windows-msvc"


def cross_stage1(build_dir: str, aot_target: str) -> int:
    """Cross stage 1 on the Windows arm64 row: build the x86_64 Halide
    generators and run them (target dng_all_aot) with
    DNG_AOT_TARGET_OVERRIDE=<aot_target>. Same DNG_HOST_GENERATORS_ONLY
    mechanism as macos_build.yml's cross stage 1; the AOT output lands in
    <build_dir>/halide_generated, which stage 2 consumes via
    DNG_PREBUILT_AOT_DIR in the same job. Configure and build logs are
    written to files (cross_stage1_configure.log / cross_stage1_build.log)
    and replayed; each RC is emitted as its own marker."""
    env = dict(os.environ)
    env["CFLAGS"] = _STAGE1_HOST_TARGET
    env["CXXFLAGS"] = _STAGE1_HOST_TARGET
    configure = [
        "cmake", "-S", "native", "-B", build_dir, "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_C_COMPILER=clang-cl",
        "-DCMAKE_CXX_COMPILER=clang-cl",
        "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
        "-DDNG_HOST_GENERATORS_ONLY=ON",
        f"-DDNG_AOT_TARGET_OVERRIDE={aot_target}",
    ]
    rc = run.run_to_file(configure, "cross_stage1_configure.log", env=env).returncode
    report.plain(Path("cross_stage1_configure.log").read_text(errors="replace").rstrip("\n"))
    report.marker("CROSS_STAGE1_CONFIGURE_RC", rc)
    if rc != 0:
        return rc
    build = ["cmake", "--build", build_dir, "--target", "dng_all_aot", "--", "-v", "-k", "0"]
    rc = run.run_to_file(build, "cross_stage1_build.log", env=env).returncode
    report.plain(Path("cross_stage1_build.log").read_text(errors="replace").rstrip("\n"))
    report.marker("CROSS_STAGE1_RC", rc)
    aot_dir = Path(build_dir) / "halide_generated"
    listing = sorted(p.name for p in aot_dir.iterdir()) if aot_dir.is_dir() else []
    report.plain(f"--- AOT artifacts in {aot_dir}: {len(listing)}")
    for name in listing:
        report.plain(name)
    if rc == 0 and not listing:
        report.error(f"stage 1 reported success but {aot_dir} is empty -- nothing for stage 2 to link.")
        return 1
    return rc
