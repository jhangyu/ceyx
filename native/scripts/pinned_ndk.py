"""The one resolver of the Android NDK for local builds and gates.

The pin is `targets.spec("android")["ndk_version"]` (e.g. "r30"), the same
value the Android workflows pin. A local build uses the installed NDK whose
major version equals the pin and nothing else: an explicit path of another
major version, or no installed NDK of the pinned major version, is an error
naming the expected and the found version. There is no fallback to another NDK.
"""

from __future__ import annotations

import os
import re
import sys
from pathlib import Path
from typing import Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ci import targets  # noqa: E402 - needs the sys.path entry above

_PIN_RE = re.compile(r"r(\d+)[a-z]?")
_REVISION_RE = re.compile(r"^Pkg\.Revision\s*=\s*(\d+)\.", re.MULTILINE)
_TOOLCHAIN = Path("build") / "cmake" / "android.toolchain.cmake"


def pinned_major() -> int:
    pin = targets.spec("android")["ndk_version"]
    match = _PIN_RE.fullmatch(pin)
    if not match:
        raise ValueError(f"targets.py android ndk_version {pin!r} does not look like 'r<major>[letter]'")
    return int(match.group(1))


def _installed_roots() -> list[Path]:
    sdk_roots: list[Path] = []
    for env_var in ("ANDROID_SDK_ROOT", "ANDROID_HOME"):
        value = os.environ.get(env_var)
        if value:
            sdk_roots.append(Path(value).expanduser())
    sdk_roots.append(Path.home() / "Library" / "Android" / "sdk")
    sdk_roots.append(Path("/opt/homebrew/share/android-commandlinetools"))
    roots: list[Path] = []
    for sdk_root in sdk_roots:
        ndk_dir = sdk_root / "ndk"
        if ndk_dir.is_dir():
            roots.extend(entry for entry in sorted(ndk_dir.iterdir()) if (entry / _TOOLCHAIN).exists())
    return roots


def _major_of(root: Path) -> Optional[int]:
    properties = root / "source.properties"
    if not properties.is_file():
        return None
    match = _REVISION_RE.search(properties.read_text(encoding="utf-8"))
    return int(match.group(1)) if match else None


def resolve(explicit: Optional[str]) -> Path:
    """The NDK root to build with. `explicit` is --android-ndk / ANDROID_NDK_HOME (or None)."""
    wanted = pinned_major()
    if explicit:
        root = Path(explicit).expanduser().resolve()
        if not (root / _TOOLCHAIN).exists():
            raise RuntimeError(f"NDK root {root} has no {_TOOLCHAIN}; expected NDK r{wanted}")
        found = _major_of(root)
        if found != wanted:
            raise RuntimeError(f"NDK root {root} is major version {found}, expected r{wanted} (targets.py android ndk_version)")
        return root
    installed = [(root, _major_of(root)) for root in _installed_roots()]
    matching = [root for root, major in installed if major == wanted]
    if not matching:
        raise RuntimeError(
            f"no NDK r{wanted} installed (targets.py android ndk_version); "
            f"found {[f'{root} (r{major})' for root, major in installed] or 'none'}; "
            f"install one (sdkmanager --list shows 'ndk;{wanted}.<minor>.<build>') and pass --android-ndk"
        )
    return matching[-1]
