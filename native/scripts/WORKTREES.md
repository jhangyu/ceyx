# Building and testing in a linked git worktree

A linked worktree (`git worktree add scratch/<task>/wt-<name>`) must not get its own build tree
outside the shared output root, its own third-party copy, or multi-GB test artifacts. A mechanical
guard refuses all three.

## Workflow

```bash
git worktree add scratch/<task>/wt-<name> -b <branch>
cd scratch/<task>/wt-<name>
python3 native/scripts/worktree_outputs.py link      # the entry scripts also call it
python3 native/scripts/build_native_watchdog.py --target test_decode
python3 native/tests/run_tests.py --group host
```

The location rules (which worktree paths are symbolic links into `MAIN/worktree-outputs/<ID>/`
and into `MAIN/native/third_party`) are in the module docstring of
`native/scripts/worktree_outputs.py`; `python3 native/scripts/worktree_outputs.py show` prints them
for the current checkout. Fetch dependencies once, in the main tree.

## The guard

The guard acts only in a linked worktree: a checkout whose own git dir differs from the common
git dir. The main tree, the fresh clone of `ci.py prepush` and a CI checkout are not linked
worktrees, so the guard does not change them.

- `native/cmake/worktree_guard.cmake` runs first in every CMake configure (build scripts, Gradle,
  manual `cmake`, future scripts). It refuses a build dir whose real path is outside
  `MAIN/worktree-outputs/<ID>/`, and a git-ignored `native/third_party` entry that does not
  resolve into `MAIN/native/third_party`.
- `native/scripts/worktree_guard.py` is called by `build_deps.py` (dependency destination),
  `run_tests.py` (artifact dir) and `run_decode_matrix.py`. In each linked worktree run it also
  refuses any git-ignored real directory or file larger than 32 MB, whatever its name, so output
  that a new script writes into the worktree is caught too.
  Run it directly: `python3 native/scripts/worktree_guard.py check`.

Each refusal names the expected path, the actual path and the fix.
