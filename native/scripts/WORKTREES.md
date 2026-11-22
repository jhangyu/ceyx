# Building and testing in a linked git worktree

A linked worktree (`git worktree add scratch/<task>/wt-<name>`) must not get its own build tree,
third-party copy or multi-GB test artifacts. Output goes to one shared place in the main tree.
A mechanical guard refuses anything else.

## Workflow

```bash
git worktree add scratch/<task>/wt-<name> -b <branch>
cd scratch/<task>/wt-<name>
python3 native/scripts/worktree_outputs.py link      # make the links (the entry scripts also call it)
python3 native/scripts/build_native_watchdog.py --target test_decode
python3 native/tests/run_tests.py --group host
```

`link` makes these symbolic links in the worktree. MAIN is the main tree and ID is the basename of
the worktree's own git dir:

| worktree path | links to |
|---|---|
| `native/build` | `MAIN/worktree-outputs/<ID>/native-build` |
| `native/build-android` | `MAIN/worktree-outputs/<ID>/native-build-android` |
| `artifacts` | `MAIN/worktree-outputs/<ID>/artifacts` |
| each git-ignored `native/third_party` entry | the same path in MAIN |

Fetch dependencies once, in MAIN (`python3 native/scripts/build_deps.py fetch halide`).
`MAIN/worktree-outputs/<ID>` is deleted by `link` after its worktree is removed.

## The guard

The guard acts only in a linked worktree, which is a checkout whose own git dir differs from the
common git dir. The main tree, the fresh clone of `ci.py prepush` and a CI checkout are not
linked worktrees, so the guard does not change them.

- `native/cmake/worktree_guard.cmake` runs first in every CMake configure. It refuses a build dir
  outside `MAIN/worktree-outputs/<ID>/`, and refuses a git-ignored `native/third_party` entry that
  does not resolve into `MAIN/native/third_party`.
- `native/scripts/worktree_guard.py` is called by the build, dependency and test entry scripts.
  It refuses an artifact dir or dependency destination outside the approved places. It also
  refuses any git-ignored real directory in the worktree that is larger than 32 MB, whatever its
  name, so an output dir invented by a new script is caught too.
  Run it directly: `python3 native/scripts/worktree_guard.py check`.

Each refusal names the expected path, the actual path and the fix.

Known limitation: Gradle's `externalNativeBuild` configures in `app/android/app/.cxx`, inside the
worktree, so the CMake guard refuses `flutter build apk` in a linked worktree. Build the APK in the
main tree.
