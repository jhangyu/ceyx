#!/usr/bin/env python3
"""Refuse per-worktree build output, artifacts and third-party copies (native/scripts/WORKTREES.md).

Python half of the guard; native/cmake/worktree_guard.cmake is the CMake half. Every check is a
no-op outside a linked git worktree (main tree, prepush's fresh clone, CI checkout).

  require_under_output_root(kind, path)  a build or artifact dir must resolve under
                                          MAIN/worktree-outputs/<ID>/
  require_under_main_third_party(path)    a dependency destination must resolve under
                                          MAIN/native/third_party/
  require_small_worktree_footprint()      no git-ignored real directory or file in the worktree may
                                          exceed IGNORED_DIRECTORY_LIMIT_BYTES; this catches output
                                          dirs that future scripts invent, whatever their name

CLI: python3 native/scripts/worktree_guard.py check   (exit 0 = clean, 1 = refused)
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

from worktree_outputs import output_root, shared_third_party_dir, worktree_id  # sibling; callers have native/scripts on sys.path

REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
IGNORED_DIRECTORY_LIMIT_BYTES = 32 * 1024 * 1024  # logs and caches stay well below; any build tree is above
FIX = "run `python3 native/scripts/worktree_outputs.py link` in the worktree; see native/scripts/WORKTREES.md"


class WorktreeGuardError(SystemExit):
    def __init__(self, what: str, expected: str, actual: Path, fix: str = FIX):
        super().__init__(
            f"[worktree guard] {what} refused in linked worktree {REPOSITORY_ROOT}\n"
            f"  expected: {expected}\n  actual:   {actual}\n  fix:      {fix}")


def is_linked_worktree() -> bool:
    return worktree_id() is not None


def _is_under(candidate: Path, parent: Path) -> bool:
    candidate_text = os.path.normcase(os.path.realpath(candidate))
    parent_text = os.path.normcase(os.path.realpath(parent))
    return candidate_text == parent_text or candidate_text.startswith(parent_text + os.sep)


def require_under_output_root(kind: str, path: Path) -> None:
    if is_linked_worktree() and not _is_under(path, output_root()):
        raise WorktreeGuardError(f"{kind} dir", f"under {output_root()}{os.sep}", Path(os.path.realpath(path)))


def require_under_main_third_party(path: Path) -> None:
    shared = shared_third_party_dir()
    if is_linked_worktree() and not _is_under(path, shared):
        raise WorktreeGuardError("dependency destination", f"under {shared}{os.sep}", Path(os.path.realpath(path)),
                                 fix=f"omit --dest so the dependency lands in {shared}; then " + FIX)


def _real_directory_size(directory: Path) -> int:
    total = 0
    for parent, _, file_names in os.walk(directory):  # os.walk does not follow symlinks
        for name in file_names:
            file_path = Path(parent) / name
            if not file_path.is_symlink():
                total += file_path.stat().st_size
    return total


def require_small_worktree_footprint() -> None:
    if not is_linked_worktree():
        return
    listing = subprocess.run(
        ["git", "-C", str(REPOSITORY_ROOT), "ls-files", "--others", "--ignored", "--exclude-standard", "--directory"],
        capture_output=True, text=True)
    if listing.returncode != 0:
        raise SystemExit(f"[worktree guard] git ls-files failed in {REPOSITORY_ROOT} "
                         f"(expected exit 0, got {listing.returncode}): {listing.stderr.strip()}")
    for entry in listing.stdout.splitlines():
        path = REPOSITORY_ROOT / entry.rstrip("/")
        if path.is_symlink():
            continue
        size = _real_directory_size(path) if path.is_dir() else path.stat().st_size
        if size > IGNORED_DIRECTORY_LIMIT_BYTES:
            raise WorktreeGuardError(
                f"{size // (1024 * 1024)} MB git-ignored path",
                f"build output under {output_root()}{os.sep}, third-party content linked to "
                f"{shared_third_party_dir()}, ignored real paths <= "
                f"{IGNORED_DIRECTORY_LIMIT_BYTES // (1024 * 1024)} MB", path,
                fix=f"delete {path} (regenerable), point the producing script at output_root(); then " + FIX)


def main(arguments: list[str]) -> int:
    if arguments != ["check"]:
        print(__doc__, file=sys.stderr)
        return 2
    require_small_worktree_footprint()
    for name, kind in (("native/build", "build"), ("native/build-android", "Android build"), ("artifacts", "artifact")):
        if (REPOSITORY_ROOT / name).exists():
            require_under_output_root(kind, REPOSITORY_ROOT / name)
    print(f"[worktree guard] OK ({'linked worktree ' + str(worktree_id()) if is_linked_worktree() else 'not a linked worktree'})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
