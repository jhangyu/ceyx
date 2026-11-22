"""Fetch the vendored Halide v22.1.0 binary distribution. Exposed as
``build_deps.py fetch halide``.

Migration ruling (2026-09-01, contract item 11 / ENTRY-POINT RULE,
``docs/logs/2026-09-01/contract-windows-codec-round.md``): every CI fetch
script MIGRATES into a ``build_deps.py`` subcommand.

Source: from Halide 22 on, upstream publishes no binary assets on its GitHub
release page (https://github.com/halide/Halide/releases/tag/v22.1.0 has zero
assets). The C++ compiler distribution -- headers, ``libHalide`` (shared),
``libHalide_GenGen.a`` and the ``Halide``/``HalideHelpers`` CMake package --
ships as the ``halide-bin`` wheel on PyPI (https://pypi.org/project/halide-bin/22.1.0/),
one per host platform. A wheel is a zip; its ``halide/`` directory is the
install prefix. Every wheel is pinned by its PyPI SHA-256 and verified before
extraction.

No external ``curl``/``tar``/``unzip`` process: downloads go through
:func:`deps.fetch.fetch_tarball` (``urllib.request`` + SHA-256) and the wheel
is read with stdlib :mod:`zipfile`, so there is no argv for a shell to
mis-parse.
"""
from __future__ import annotations

import platform as platform_module
import shutil
import zipfile
from pathlib import Path
from tempfile import TemporaryDirectory
from typing import Optional, Tuple

try:  # pragma: no cover - import style depends on how the caller invokes us
    from .fetch import FetchError, fetch_tarball, reuse_worktree_dist
except ImportError:  # pragma: no cover - fallback for direct script execution
    from fetch import FetchError, fetch_tarball, reuse_worktree_dist  # type: ignore[no-redef]

HALIDE_VERSION = "22.1.0"
# Files and SHA-256 digests transcribed from https://pypi.org/pypi/halide-bin/22.1.0/json
# (read 2026-11-22).
HALIDE_WHEEL_BASE = "https://files.pythonhosted.org/packages/py3/h/halide-bin"
# Wheel prefix holding the install tree (bin/, include/, lib/, share/).
_WHEEL_PREFIX = "halide/"

# (uname -s equivalent, normalised arch) -> (wheel platform tag, wheel SHA-256)
_PLATFORM_TABLE = {
    ("Darwin", "arm64"): (
        "macosx_11_0_arm64",
        "abc21aa916ff97464652a07a93d20e1cfc1d27a28c70b3039e9827b7df55ad06",
    ),
    ("Darwin", "x86_64"): (
        "macosx_11_0_x86_64",
        "4d2a2f6be115d26e128eb66aa89d50072fcaad1915916eb06510d8b91c5c512f",
    ),
    ("Linux", "arm64"): (
        "manylinux_2_27_aarch64.manylinux_2_28_aarch64",
        "3e74032d939ec7467e986d8104a304546e977f148f649f91b8c004953b24f667",
    ),
    ("Linux", "x86_64"): (
        "manylinux_2_27_x86_64.manylinux_2_28_x86_64",
        "fa445243347cf5e8fc4704718f5295f63184f4abd9d920d8a4ef80e2ce94d8d7",
    ),
    ("Windows", "x86_64"): (
        "win_amd64",
        "246e645193293b1b33ffc8659b2049a97299e5c36e1a2db9384791158105f31d",
    ),
}


class HalideFetchError(FetchError):
    """Raised when the host platform/arch is unsupported or the fetched
    archive has an unexpected layout."""


def _fail(message: str) -> HalideFetchError:
    return HalideFetchError(f"[halide] FAILED: {message}")


def _log(message: str) -> None:
    print(f"[halide] {message}")


def normalise_arch(system: str, machine: str) -> str:
    """Map a raw (``platform.system()``, ``platform.machine()``) pair to the
    two-way arch vocabulary this table uses (MSYS/Git-Bash reports x86_64 on
    64-bit Windows)."""
    machine = machine.lower()
    if system == "Darwin":
        if machine in ("arm64", "aarch64"):
            return "arm64"
        if machine == "x86_64":
            return "x86_64"
    elif system == "Linux":
        if machine in ("aarch64", "arm64"):
            return "arm64"
        if machine == "x86_64":
            return "x86_64"
    elif system == "Windows":
        if machine in ("x86_64", "amd64"):
            return "x86_64"
    raise _fail(f"unsupported host arch: {system}/{machine}")


def resolve_asset(system: str, machine: str) -> Tuple[str, str, str]:
    """Return ``(wheel_platform_tag, sha256, wheel_filename)`` for a raw
    ``(platform.system(), platform.machine())`` pair."""
    arch = normalise_arch(system, machine)
    key = (system, arch)
    if key not in _PLATFORM_TABLE:
        raise _fail(f"unsupported host OS: {system}")
    platform_tag, sha256 = _PLATFORM_TABLE[key]
    asset = f"halide_bin-{HALIDE_VERSION}-py3-none-{platform_tag}.whl"
    return platform_tag, sha256, asset


def halide_config_path(dest: Path) -> Optional[Path]:
    """HalideConfig.cmake inside the unpacked wheel. The wheel's library dir is
    ``lib`` on some platforms and ``lib64`` on others (aarch64 manylinux), so it
    is located, not assumed; cmake/generators.cmake locates it the same way."""
    matches = sorted(Path(dest).glob("lib*/cmake/Halide/HalideConfig.cmake"))
    return matches[0] if matches else None


def already_present(dest: Path) -> bool:
    """A dist is present when its VERSION file names the pinned version and
    the CMake package that ``find_package(Halide)`` loads exists -- an older
    dist left in place is re-fetched, not reused."""
    dest = Path(dest)
    version_file = dest / "VERSION"
    if not version_file.is_file() or halide_config_path(dest) is None:
        return False
    first_line = version_file.read_text(encoding="utf-8").splitlines()[:1]
    return first_line == [f"halide/Halide@v{HALIDE_VERSION}"]


def extract_wheel_prefix(archive_path: Path, dest: Path) -> None:
    """Extract the wheel's ``halide/`` tree into ``dest`` (prefix stripped),
    keeping each member's POSIX mode bits so tools under bin/ stay
    executable. Members outside the prefix (``*.dist-info``, ``*.data``) are
    wheel metadata and are skipped."""
    dest = Path(dest)
    dest.mkdir(parents=True, exist_ok=True)
    root = dest.resolve()
    extracted = 0
    with zipfile.ZipFile(archive_path) as zf:
        for info in zf.infolist():
            if not info.filename.startswith(_WHEEL_PREFIX) or info.is_dir():
                continue
            relative = info.filename[len(_WHEEL_PREFIX):]
            target = (dest / relative).resolve()
            if root not in target.parents:
                raise _fail(f"wheel member escapes the destination: {info.filename!r} -> {target}")
            target.parent.mkdir(parents=True, exist_ok=True)
            with zf.open(info) as src, target.open("wb") as out:
                shutil.copyfileobj(src, out)
            mode = (info.external_attr >> 16) & 0o777
            if mode:
                target.chmod(mode)
            extracted += 1
    if extracted == 0:
        raise _fail(f"no '{_WHEEL_PREFIX}' members in {Path(archive_path).name}")


def fetch(dest: Optional[Path] = None, *, force: bool = False, host_arch: Optional[str] = None) -> Path:
    """Fetch (or reuse) the Halide v22 dist into ``dest`` (default
    ``native/third_party/halide``).

    ``host_arch`` (canonical "x86_64"/"arm64") selects the Halide HOST dist
    explicitly instead of detecting it from ``platform.machine()``. It exists
    for the windows-arm64 leg (contract R-9): upstream publishes no
    Windows-arm64 wheel, so that leg fetches the x86-64 one and runs its
    generators under Windows-on-ARM x64 emulation. Never inferred -- an
    unsupported detected host still fails loudly."""
    native_dir = Path(__file__).resolve().parents[2]
    dest = Path(dest) if dest is not None else native_dir / "third_party" / "halide"
    if not force and already_present(dest):
        _log(f"third_party/halide already present ({dest}) -- nothing to do.")
        return dest

    # 2026-09-20 parking-lot fix (item 2): a fresh `git worktree add` has no
    # copy of this gitignored dist -- if the main tree already fetched the
    # pinned one, symlink to that instead of re-downloading. No-ops (returns
    # False) outside a linked worktree, or if the main tree has no valid dist
    # of its own yet, in which case the normal download below still runs.
    if not force and reuse_worktree_dist(dest, is_valid=already_present):
        _log(f"third_party/halide symlinked from the main tree's dist ({dest} -> {dest.resolve()}) -- nothing to fetch.")
        return dest

    system = platform_module.system()
    machine = host_arch if host_arch is not None else platform_module.machine()
    _, sha256, asset = resolve_asset(system, machine)
    url = f"{HALIDE_WHEEL_BASE}/{asset}"

    if dest.is_symlink():
        raise _fail(f"{dest} is a symlink (to {dest.resolve()}); remove it before fetching so the fetch cannot write into the tree it points to")
    if dest.exists():
        shutil.rmtree(dest)
    with TemporaryDirectory() as tmp:
        archive_path = Path(tmp) / asset
        _log(f"downloading {asset} (host: {system}/{machine}) ...")
        fetch_tarball(url, sha256, archive_path)
        extract_wheel_prefix(archive_path, dest)

    version_text = (
        f"halide/Halide@v{HALIDE_VERSION}\n"
        f"binary_provenance: halide-bin wheel from https://pypi.org/project/halide-bin/{HALIDE_VERSION}/\n"
        f"asset: {asset}\n"
        f"sha256: {sha256}\n"
        "abi_notes: schedule changes break AOT artifacts; bump requires full regen.\n"
    )
    (dest / "VERSION").write_text(version_text, encoding="utf-8")
    _log(f"OK -- dist ready at {dest}")
    return dest


def main(argv: Optional[list] = None) -> int:
    import argparse
    import sys

    parser = argparse.ArgumentParser(prog="deps.fetch_halide")
    parser.add_argument("--dest", default=None, help="override native/third_party/halide")
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args(argv)
    try:
        fetch(Path(args.dest) if args.dest else None, force=args.force)
    except HalideFetchError as exc:
        print(str(exc), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
