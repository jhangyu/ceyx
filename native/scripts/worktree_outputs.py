"""Where a linked git worktree keeps its build trees, test artifacts and fetched
third-party dependencies, so N worktrees do not hold N copies of each.

The main tree is unchanged: its native/build, native/build-android, artifacts
and native/third_party stay real directories. In a linked worktree:

  <worktree>/native/build          -> MAIN/worktree-outputs/<id>/native-build
  <worktree>/native/build-android  -> MAIN/worktree-outputs/<id>/native-build-android
  <worktree>/artifacts             -> MAIN/worktree-outputs/<id>/artifacts
  <worktree>/app/android/app/.cxx  -> MAIN/worktree-outputs/<id>/app-android-cxx
  ... and the Flutter output dirs of app/ and plugin/: OUTPUT_LINKS is the one table
  that both these links and native/scripts/worktree_guard.py read.
  <worktree>/native/third_party/<fetched dependency entry> -> the same path in MAIN

MAIN is the main tree root and <id> is the worktree's git admin name (the
basename of its `git rev-parse --git-dir`, unique per repository). Each
worktree keeps its own build tree because generator sources differ per branch;
the paths stay symbolic links because Python, Dart and C++ consumers resolve
<repo>/native/build and <repo>/artifacts directly. A fetched dependency is one
whole git-ignored native/third_party/<name> directory, or the ignored entries of
a directory whose only tracked file is PROVENANCE.md (heif-dist, libraw, ...).
Every git-ignored test sample under image_samples/ (dotfiles excepted) is
linked to the main tree's copy the same way, and so is native/vcpkg-installed.

Every entry point that builds, fetches or writes artifacts calls
ensure_worktree_output_links(); it also deletes the output directories of
worktrees that git no longer knows. Manual use:

  python3 native/scripts/worktree_outputs.py link     # create links, prune stale outputs
  python3 native/scripts/worktree_outputs.py show     # print the resolved locations
"""
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Optional

REPO = Path(__file__).resolve().parents[2]
OUTPUT_ROOT_NAME = "worktree-outputs"
OWNER_FILE_NAME = ".owner"
THIRD_PARTY = "native/third_party"
SAMPLES = "image_samples"
VCPKG_INSTALLED = "native/vcpkg-installed"  # build_native_watchdog.py's default vcpkg prefix root
PROVENANCE_FILE_NAME = "PROVENANCE.md"
# Repo-relative path in the worktree -> child directory of its output root.
OUTPUT_LINKS = {
    "native/build": "native-build",
    "native/build-android": "native-build-android",
    "artifacts": "artifacts",
    "app/android/app/.cxx": "app-android-cxx",  # Gradle's externalNativeBuild CMake tree
    "app/android/build": "app-android-build",  # Gradle root project output of flutter build apk
    # Flutter, Gradle and Xcode output of the example app and the plugin (flutter build/test, pub).
    "app/build": "app-build",
    "app/dist": "app-dist",  # build_native_watchdog.py's published app bundles
    "app/.dart_tool": "app-dart-tool",
    "plugin/build": "plugin-build",
    "plugin/.dart_tool": "plugin-dart-tool",
}


class WorktreeOutputError(RuntimeError):
    pass


def _git(repo: Path, *arguments: str) -> str:
    completed = subprocess.run(["git", "-C", str(repo), *arguments], capture_output=True, text=True)
    if completed.returncode != 0:
        raise WorktreeOutputError(
            f"git {' '.join(arguments)} in {repo} failed with exit code {completed.returncode} "
            f"(expected 0): {completed.stderr.strip()}")
    return completed.stdout


def _git_dirs(repo: Path) -> Optional[tuple[Path, Path]]:
    """(own git dir, common git dir), or None for a checkout without git
    metadata (a source archive), which is treated like a main tree."""
    if not (repo / ".git").exists():
        return None
    output = _git(repo, "rev-parse", "--path-format=absolute", "--git-dir", "--git-common-dir").split("\n")
    return Path(output[0]).resolve(), Path(output[1]).resolve()


def worktree_id(repo: Path = REPO) -> Optional[str]:
    """The linked worktree's git admin name, or None in the main tree."""
    dirs = _git_dirs(repo)
    if dirs is None or dirs[0] == dirs[1]:
        return None
    return dirs[0].name


def main_tree_root(repo: Path = REPO) -> Path:
    dirs = _git_dirs(repo)
    return repo.resolve() if dirs is None else dirs[1].parent


def output_root(repo: Path = REPO) -> Optional[Path]:
    """MAIN/worktree-outputs/<id> for a linked worktree, None in the main tree."""
    identifier = worktree_id(repo)
    return None if identifier is None else main_tree_root(repo) / OUTPUT_ROOT_NAME / identifier


def fetched_third_party_entries(main: Path) -> list[str]:
    """Repo-relative paths of the fetched dependency entries present in MAIN."""
    ignored = _git(main, "ls-files", "--others", "--ignored", "--exclude-standard", "--directory", THIRD_PARTY)
    tracked = set(_git(main, "ls-files", THIRD_PARTY).split("\n"))
    entries = []
    for path in filter(None, ignored.split("\n")):
        parts = path.rstrip("/").split("/")
        if len(parts) == 3:  # a whole native/third_party/<name> directory is ignored
            entries.append(path.rstrip("/"))
        elif len(parts) == 4:
            dependency = "/".join(parts[:3])
            tracked_here = {name for name in tracked if name.startswith(dependency + "/")}
            if tracked_here == {f"{dependency}/{PROVENANCE_FILE_NAME}"}:
                entries.append(path.rstrip("/"))
    return entries


def sample_entries(main: Path) -> list[str]:
    """Repo-relative paths of the git-ignored test samples present in MAIN."""
    ignored = _git(main, "ls-files", "--others", "--ignored", "--exclude-standard", "--directory", SAMPLES)
    return [path.rstrip("/") for path in filter(None, ignored.split("\n"))
            if not Path(path.rstrip("/")).name.startswith(".")]


def _link(path: Path, target: Path) -> None:
    if path.is_symlink():
        if path.resolve() == target.resolve():
            return
        path.unlink()  # a link to elsewhere holds no data
    elif path.exists():
        raise WorktreeOutputError(
            f"{path} is a real {'directory' if path.is_dir() else 'file'}; expected a symbolic link to {target}. "
            f"Fix: delete {path} (build output and fetched dependencies are regenerable), then run "
            f"python3 native/scripts/worktree_outputs.py link")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.symlink_to(target, target_is_directory=target.is_dir())


def prune_stale_outputs(main: Path) -> list[Path]:
    """Delete MAIN/worktree-outputs/<id> when MAIN/.git/worktrees/<id> is gone."""
    root = main / OUTPUT_ROOT_NAME
    if not root.is_dir():
        return []
    removed = [child for child in root.iterdir() if not (main / ".git" / "worktrees" / child.name).is_dir()]
    for child in removed:
        shutil.rmtree(child)
    return removed


def ensure_worktree_output_links(repo: Path = REPO) -> Optional[Path]:
    """In a linked worktree: prune stale outputs, then create every link listed
    in the module docstring. Returns the output root, or None in the main tree."""
    root = output_root(repo)
    if root is None:
        return None
    main = main_tree_root(repo)
    prune_stale_outputs(main)
    owner = root / OWNER_FILE_NAME
    if root.exists() and (not owner.is_file() or owner.read_text(encoding="utf-8") != str(repo.resolve())):
        shutil.rmtree(root)  # git reused this admin name for a new worktree
    root.mkdir(parents=True, exist_ok=True)
    owner.write_text(str(repo.resolve()), encoding="utf-8")
    for relative, child in OUTPUT_LINKS.items():
        (root / child).mkdir(exist_ok=True)
        _link(repo / relative, root / child)
    shared_inputs = fetched_third_party_entries(main) + sample_entries(main)
    if (main / VCPKG_INSTALLED).is_dir():
        shared_inputs.append(VCPKG_INSTALLED)
    for relative in shared_inputs:
        _link(repo / relative, main / relative)
    return root


def shared_third_party_dir(repo: Path = REPO) -> Path:
    """Where fetched dependencies are written: MAIN/native/third_party."""
    return main_tree_root(repo) / THIRD_PARTY


def main(argv: Optional[list] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["link", "show"])
    args = parser.parse_args(argv)
    try:
        if args.command == "link":
            root = ensure_worktree_output_links()
            print(f"[worktree_outputs] {'main tree: nothing to link' if root is None else f'linked to {root}'}")
        else:
            print(f"main tree root: {main_tree_root()}")
            print(f"worktree id:    {worktree_id()}")
            print(f"output root:    {output_root()}")
    except WorktreeOutputError as error:
        print(f"[worktree_outputs] error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
