"""LLVM OpenMP runtime (libomp) dist for Windows and macOS, built from source.

ONE recipe, ONE pinned LLVM tag, two platforms (project rule: similar needs share
one module): fetch the hash-pinned ``llvm-project`` tarball, extract ``openmp/``
plus the shared ``cmake/``, configure with the platform's compiler, build,
install, assert, stamp ``.pins``. Exposed as ``build_deps.py build libomp-stack
--platform windows|macos --arch <arch>``.

WINDOWS (user ruling R-11, 2026-10-02; Halcyon docs/logs/2026-09-30/armci-contract.md):
Microsoft ships the LLVM OpenMP runtime (``libomp140.<arch>.dll``) only under
``debug_nonredist`` on the windows-11-arm image, i.e. not redistributable, and
vcomp140 (OpenMP 2.0) is not an option because RawSpeed3 compiles OpenMP 3.0-4.5
constructs into the decoder. So the runtime is built here for x86_64 AND arm64
with clang-cl. ``OPENMP_MSVC_NAME_SCHEME=ON`` is LLVM's own option for the
Visual-Studio spelling (openmp/runtime/CMakeLists.txt:406-410): the DLL is
``libomp140.<LIBOMP_ARCH>.dll`` and its import library ``libomp.lib``.
CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded (static CRT) must be set explicitly
(CMP0091=NEW makes upstream's /MD->/MT string rewrite a no-op);
``assert_static_crt`` proves it took effect.

MACOS (user ruling 2026-11-22, ruling 4a; version principle: shipped binaries
support the oldest possible OS): the runtime is built here for arm64 and x86_64
(one per-arch dist, the x86_64 one cross-built on an arm64 host) with the
project's own deployment target, replacing the Homebrew bottles the repo vendored
before. A Homebrew bottle is stamped for the bottle builder's macOS (libomp
arm64 22.1.8 = minos 15.0, x86_64 = 14.0), which set the shipped floor above the
decoder's own 11.0. ``CMAKE_INSTALL_NAME_DIR=@rpath`` stamps the install name the
decoder links by.

VERSION: LLVM_VERSION is the newest stable LLVM release (GitHub releases,
``llvmorg-23.1.6``, 2026-11-17); one runtime version serves both platforms and
every compiler at or below it (the export table is append-only, dllexports keeps
fixed ordinals "to maintain backwards compatible exports order",
openmp/runtime/src/CMakeLists.txt:345). LLVM_SHA256 is the release asset digest
recorded by GitHub, re-verified by hashing the downloaded file. LLVM publishes
only the monolithic source tarball; only ``openmp/`` and ``cmake/`` are extracted.

NO SHELL, ANYWHERE: every external tool runs through ``deps/run.py`` as an argv
list with ``shell=False`` (see win_webp_dist.py's docstring).
"""
from __future__ import annotations

import shutil
import sys
import tarfile
from pathlib import Path
from typing import Optional

try:  # pragma: no cover - import style depends on how the caller invokes us
    from . import win_pe
    from .fetch import fetch_tarball, verify_sha256
    from .run import SubprocessError, run
except ImportError:  # pragma: no cover - fallback for direct script execution
    import win_pe  # type: ignore[no-redef]
    from fetch import fetch_tarball, verify_sha256  # type: ignore[no-redef]
    from run import SubprocessError, run  # type: ignore[no-redef]

PLATFORMS = ("windows", "macos")

LLVM_VERSION = "23.1.6"
LLVM_TAG = f"llvmorg-{LLVM_VERSION}"
LLVM_URL = f"https://github.com/llvm/llvm-project/releases/download/{LLVM_TAG}/llvm-project-{LLVM_VERSION}.src.tar.xz"
LLVM_SHA256 = "d3b86ab29cfb4445a6652e5c2642ccc75e04e38084dde3701d323320f35a31da"

# Only these entries of the monolithic tarball are extracted. Since LLVM 23 the
# legacy standalone ``cmake openmp/`` build is a FATAL_ERROR
# (openmp/CMakeLists.txt:24-30); the supported mode configures
# ``runtimes/ -DLLVM_ENABLE_RUNTIMES=openmp``, which reads openmp/ (the project),
# cmake/ (LLVM_COMMON_CMAKE_UTILS), llvm/cmake (runtimes/CMakeLists.txt:39-40),
# llvm/utils (llvm-lit, :437) and third-party/unittest (gtest, :352).
_SRC_ROOT = f"llvm-project-{LLVM_VERSION}.src"
_EXTRACT_PREFIXES = ("openmp", "cmake", "runtimes", "llvm/cmake", "llvm/utils", "third-party/unittest")

# Canonical arch (native/deps/arch_map.toml) -> LIBOMP_ARCH, which is also the
# Windows DLL-name suffix under OPENMP_MSVC_NAME_SCHEME.
LIBOMP_ARCH = {"x86_64": "x86_64", "arm64": "aarch64"}

# macOS deployment floor of every shipped binary: the single value in
# native/CMakeLists.txt (CMAKE_OSX_DEPLOYMENT_TARGET) and native/deps/manifest.toml.
MACOS_DEPLOYMENT_TARGET = "11.0"
MACOS_LIB = "lib/libomp.dylib"
MACOS_INSTALL_NAME = "@rpath/libomp.dylib"
WINDOWS_IMPORT_LIB = "lib/libomp.lib"

REQUIRED_HEADERS = ("include/omp.h",)
# Entry points the decoder's -fopenmp code generation calls; a runtime missing
# them links but cannot run a parallel region.
REQUIRED_EXPORTS = ("__kmpc_fork_call", "__kmpc_for_static_init_4", "omp_get_num_threads")
# Unconsumed alias copies/symlinks LLVM installs; removed so the committed dist
# holds only what ships. Windows: openmp/runtime/src/CMakeLists.txt:413-421.
# macOS: the libiomp5/libgomp symlinks (measured installed by 23.1.6).
_ALIAS_FILES = {"windows": ("bin/libiomp5md.dll", "lib/libiomp5md.lib"), "macos": ("lib/libiomp5.dylib", "lib/libgomp.dylib", "lib/libgomp.1.dylib")}

_CMAKE_ARGS_BASE = {
    "windows": (
        "-DCMAKE_C_COMPILER=clang-cl",
        "-DCMAKE_CXX_COMPILER=clang-cl",
        "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
        "-DOPENMP_MSVC_NAME_SCHEME=ON",
    ),
    "macos": (f"-DCMAKE_OSX_DEPLOYMENT_TARGET={MACOS_DEPLOYMENT_TARGET}", "-DCMAKE_INSTALL_NAME_DIR=@rpath"),
}


class LibompError(RuntimeError):
    """Raised when any stage of the libomp assembly fails."""


def _fail(message: str) -> LibompError:
    return LibompError(f"[libomp] FAILED: {message}")


def _log(message: str) -> None:
    print(f"[libomp] {message}")


def _require_platform(platform: str) -> None:
    if platform not in PLATFORMS:
        raise _fail(f"unsupported platform {platform!r} (known: {list(PLATFORMS)})")


def _require_arch(arch: str) -> None:
    if arch not in LIBOMP_ARCH:
        raise _fail(f"unsupported arch {arch!r} (known: {sorted(LIBOMP_ARCH)})")


def runtime_relpath(platform: str, arch: str) -> str:
    """Dist-relative path of the runtime binary the decoder loads."""
    _require_platform(platform)
    _require_arch(arch)
    if platform == "windows":
        return f"bin/libomp140.{LIBOMP_ARCH[arch]}.dll"
    return MACOS_LIB


def link_relpath(platform: str) -> str:
    """Dist-relative path of the file the decoder links against."""
    return WINDOWS_IMPORT_LIB if platform == "windows" else MACOS_LIB


def compute_want_pins(*, platform: str, arch: str) -> str:
    runtime = Path(runtime_relpath(platform, arch)).name
    if platform == "windows":
        detail = f"dll={runtime} crt=MT"
    else:
        detail = f"dylib={runtime} minos={MACOS_DEPLOYMENT_TARGET}"
    return f"libomp={LLVM_TAG}:{LLVM_SHA256} platform={platform}-{arch} {detail}"


def stamp_is_current(dist: Path, want: str, *, platform: str, arch: str) -> bool:
    dist = Path(dist)
    stamp = dist / ".pins"
    if not stamp.is_file() or stamp.read_text(encoding="utf-8") != want:
        return False
    return (dist / runtime_relpath(platform, arch)).is_file() and (dist / link_relpath(platform)).is_file()


def cmake_configure_args(dist: Path, *, platform: str, arch: str) -> list:
    """Pure function (no subprocess call) so the exact argv is unit-testable
    without either toolchain."""
    _require_platform(platform)
    _require_arch(arch)
    argv = [f"-DCMAKE_INSTALL_PREFIX={dist}", "-DCMAKE_BUILD_TYPE=Release", *_CMAKE_ARGS_BASE[platform]]
    if platform == "macos":
        argv.append(f"-DCMAKE_OSX_ARCHITECTURES={arch}")
        return argv
    argv.append(f"-DLIBOMP_ARCH={LIBOMP_ARCH[arch]}")
    if arch == "arm64":
        # openmp/runtime/CMakeLists.txt:270-272 calls enable_language(ASM_MASM)
        # on every WIN32 target, and CMake's MASM lookup asks for `ml` on a
        # non-x64 target -- absent from the arm64 developer environment. No
        # MASM source is assembled on aarch64 (src/CMakeLists.txt:113-116 uses
        # z_Linux_asm.S via clang-cl), so LLVM's own MASM-compatible assembler
        # only has to satisfy that enable_language call.
        argv.append("-DCMAKE_ASM_MASM_COMPILER=llvm-ml")
    return argv


def _wanted(name: str) -> bool:
    if not name.startswith(f"{_SRC_ROOT}/"):
        return False
    relative = name[len(_SRC_ROOT) + 1:]
    return any(relative == p or relative.startswith(f"{p}/") for p in _EXTRACT_PREFIXES)


def fetch_source(stage: Path) -> Path:
    """Download+verify the llvm-project tarball, extract the needed subtrees
    into ``stage``. Returns the ``runtimes`` source directory."""
    stage = Path(stage)
    stage.mkdir(parents=True, exist_ok=True)
    tarball = stage / f"llvm-project-{LLVM_VERSION}.src.tar.xz"
    if tarball.exists():
        try:
            verify_sha256(tarball, LLVM_SHA256)
        except Exception:  # noqa: BLE001 - any verification failure means re-download
            tarball.unlink(missing_ok=True)
    if not tarball.exists():
        _log(f"downloading {LLVM_URL}")
        fetch_tarball(LLVM_URL, LLVM_SHA256, tarball)
    _log(f"verified {tarball.name} {LLVM_SHA256}")

    root = stage / _SRC_ROOT
    if root.exists():
        shutil.rmtree(root)
    # Stream mode ("r|xz"): one forward pass over a ~167 MB xz archive.
    # Random-access mode would re-decompress from the start for every member.
    with tarfile.open(tarball, "r|xz") as tf:
        for member in tf:
            if not _wanted(member.name):
                continue
            try:
                tf.extract(member, stage, filter="data")  # noqa: S202 - hash-pinned archive
            except TypeError:
                tf.extract(member, stage)  # noqa: S202 - pre-PEP-706 interpreter
    src = root / "runtimes"
    missing = [p for p in _EXTRACT_PREFIXES if not (root / p).exists()]
    if not (src / "CMakeLists.txt").is_file() or missing:
        raise _fail(f"{tarball.name} did not yield {src} and {missing} (unexpected archive layout)")
    return src


def configure_build_install(src: Path, dist: Path, build_dir: Path, *, platform: str, arch: str) -> None:
    if Path(build_dir).exists():
        shutil.rmtree(build_dir)
    argv = [
        "cmake", "-S", str(src), "-B", str(build_dir), "-G", "Ninja", "-DLLVM_ENABLE_RUNTIMES=openmp",
        *cmake_configure_args(Path(dist), platform=platform, arch=arch),
    ]
    run(argv)
    run(["cmake", "--build", str(build_dir), "--parallel", "--target", "omp"])
    run(["cmake", "--install", str(build_dir)])


def prune_aliases(dist: Path, *, platform: str) -> None:
    for relative in _ALIAS_FILES[platform]:
        (Path(dist) / relative).unlink(missing_ok=True)


def assert_layout(dist: Path, *, platform: str, arch: str) -> None:
    dist = Path(dist)
    required = (runtime_relpath(platform, arch), link_relpath(platform), *REQUIRED_HEADERS)
    missing = [r for r in required if not (dist / r).is_file()]
    if missing:
        listing = "\n".join(sorted(str(p.relative_to(dist)) for p in dist.rglob("*") if p.is_file()))
        raise _fail(f"dist is missing: {' '.join(missing)}\ncomplete listing of what WAS installed:\n{listing}")


# --- Windows assertions -----------------------------------------------------


def _read_import_lib_members(lib_path: Path, out_path: Path) -> str:
    """``llvm-ar t`` on a COFF import library lists each short-import member
    under the name of the DLL it imports from."""
    try:
        result = run(["llvm-ar", "t", str(lib_path)], check=False)
    except (OSError, SubprocessError) as exc:
        raise win_pe.PeInspectionError(
            f"could not list {lib_path} (llvm-ar: not runnable ({exc})) -- "
            "the measurement did NOT happen; this is an instrument failure"
        ) from exc
    text = (result.stdout or "") + (result.stderr or "")
    out_path.write_text(text, encoding="utf-8")
    if result.returncode != 0:
        raise win_pe.PeInspectionError(
            f"could not list {lib_path} (llvm-ar exit {result.returncode}) -- "
            "the measurement did NOT happen; this is an instrument failure"
        )
    return text


def _assert_windows(dist: Path, *, arch: str) -> None:
    name = Path(runtime_relpath("windows", arch)).name

    # The import library is what the decoder links against; it must name the
    # DLL we ship, or the decoder imports a file nobody stages.
    text = _read_import_lib_members(dist / WINDOWS_IMPORT_LIB, dist / ".libomp_implib_members.txt")
    if not win_pe.token_present_ci(text, name):
        raise win_pe.PeAssertionFailed(f"{WINDOWS_IMPORT_LIB} does not import from {name}; members as read:\n{text}")
    _log(f"ASSERT {WINDOWS_IMPORT_LIB} imports from {name} OK")

    exports = win_pe.read_exports(dist / "bin" / name, dist / ".libomp_exports.txt")
    for symbol in REQUIRED_EXPORTS:
        win_pe.assert_symbol_exported(exports, symbol, dll_name=name)
        _log(f"ASSERT export {symbol} OK")

    deps_text = win_pe.read_dependents(dist / "bin" / name, dist / ".libomp_deps.txt")
    win_pe.assert_absent(
        deps_text,
        "VCRUNTIME140",
        where=f"{name}'s import table",
        why="CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded did not take effect (dynamic CRT)",
    )
    _log("ASSERT static CRT (no VCRUNTIME140 import) OK")

    target = dist / "bin" / name
    output = None
    if shutil.which("file") is not None:
        try:
            result = run(["file", str(target)], check=False)
            if result.returncode == 0:
                output = result.stdout or ""
        except (OSError, SubprocessError):
            output = None
    if win_pe.assert_machine(output, arch, dll_names=target.name):
        _log(f"ASSERT PE32+ {arch} OK")
    else:
        _log("NOTICE: 'file' unavailable; architecture check SKIPPED (not passed).")


# --- macOS assertions -------------------------------------------------------


def _tool_text(argv: list) -> str:
    """Run a Mach-O inspection tool; any failure is an instrument failure, never
    read as an absent property."""
    result = run(argv, check=False)
    if result.returncode != 0:
        raise _fail(f"{' '.join(argv)} exited {result.returncode} -- the measurement did NOT happen: {result.stderr}")
    return result.stdout or ""


def _assert_macos(dist: Path, *, arch: str) -> None:
    dylib = str(dist / MACOS_LIB)

    archs = _tool_text(["lipo", "-archs", dylib]).split()
    if archs != [arch]:
        raise _fail(f"{MACOS_LIB} architectures {archs} != expected [{arch!r}]")
    _log(f"ASSERT lipo -archs == {arch} OK")

    build = _tool_text(["vtool", "-show-build", dylib])
    minos = [line.split()[1] for line in build.splitlines() if line.strip().startswith("minos")]
    if minos != [MACOS_DEPLOYMENT_TARGET]:
        raise _fail(f"{MACOS_LIB} minos {minos} != expected [{MACOS_DEPLOYMENT_TARGET!r}]\n{build}")
    _log(f"ASSERT minos == {MACOS_DEPLOYMENT_TARGET} OK")

    linkage = [line.split()[0] for line in _tool_text(["otool", "-L", dylib]).splitlines()[1:] if line.strip()]
    if linkage != [MACOS_INSTALL_NAME, "/usr/lib/libSystem.B.dylib"]:
        raise _fail(f"{MACOS_LIB} install name / dependencies {linkage} != [{MACOS_INSTALL_NAME!r}, libSystem]")
    _log(f"ASSERT install name {MACOS_INSTALL_NAME}, only libSystem imported OK")

    exports = _tool_text(["nm", "-gU", dylib])
    for symbol in REQUIRED_EXPORTS:
        if f" _{symbol}\n" not in exports + "\n":
            raise _fail(f"{MACOS_LIB} does not export _{symbol}")
        _log(f"ASSERT export {symbol} OK")


def vendor_license(src: Path, dist: Path) -> None:
    licence = Path(src).parent / "openmp" / "LICENSE.TXT"
    if not licence.is_file():
        raise _fail(f"no LICENSE.TXT found under {src}")
    dest = Path(dist) / "share" / "licenses" / "libomp"
    dest.mkdir(parents=True, exist_ok=True)
    shutil.copy2(licence, dest / "LICENSE.TXT")


def build(dist: Path, *, platform: str, arch: str, stage: Optional[Path] = None, force: bool = False) -> Path:
    """Build the libomp dist (runtime + link file + omp.h) into ``dist``."""
    _require_platform(platform)
    _require_arch(arch)
    dist = Path(dist)
    stage = Path(stage) if stage is not None else dist / ".stage"

    want = compute_want_pins(platform=platform, arch=arch)
    if not force and stamp_is_current(dist, want, platform=platform, arch=arch):
        _log(f"dist already at the pinned version {LLVM_TAG}")
        return dist

    src = fetch_source(stage)
    configure_build_install(src, dist, stage / "build", platform=platform, arch=arch)
    prune_aliases(dist, platform=platform)

    assert_layout(dist, platform=platform, arch=arch)
    if platform == "windows":
        _assert_windows(dist, arch=arch)
    else:
        _assert_macos(dist, arch=arch)
    vendor_license(src, dist)

    (dist / ".pins").write_text(want, encoding="utf-8")
    shutil.rmtree(stage, ignore_errors=True)
    _log(f"dist ready at {dist}")
    return dist


def main(argv: Optional[list] = None) -> int:
    """Module entry point: ``python -m deps.libomp_dist --platform P --dist <dir>``.
    The workflows use ``build_deps.py build libomp-stack``."""
    import argparse

    parser = argparse.ArgumentParser(prog="deps.libomp_dist")
    parser.add_argument("--platform", required=True, choices=PLATFORMS)
    parser.add_argument("--dist", required=True)
    parser.add_argument("--arch", default="x86_64", choices=tuple(LIBOMP_ARCH))
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args(argv)

    if args.platform == "windows":
        from .run import assert_native_windows_interpreter

        assert_native_windows_interpreter()
    try:
        build(Path(args.dist), platform=args.platform, arch=args.arch, force=args.force)
    except (LibompError, win_pe.PeInspectionError, win_pe.PeAssertionFailed) as exc:
        print(f"[libomp] {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
