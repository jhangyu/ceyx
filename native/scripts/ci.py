#!/usr/bin/env python3
"""ceyx unified CI entry point -- argparse dispatch only.

Mirrors Halcyon's shape exactly (`Halcyon/scripts/ci.py:1-26`): every
CI job body is one `python3 native/scripts/ci.py <subcommand>` line, and
the same command is runnable on a laptop. All logic lives in
`native/scripts/ci/`:

    targets.py    per-platform DATA ONLY (native/scripts/ci/targets.py)
    report.py     the only writer of MARKER=value / == banner == / ::error::
    run.py        list-argv subprocess wrapper (shell=False, RC self-capture)
    <gate>.py     one module per gate (verify_artifact, stage, orientation,
                  codec_probe, capability, minruntime, dt_needed, provision,
                  zlib_build), each registered here and nowhere else

If a function in this file grows past 15 lines it belongs in the module it
dispatches to (Halcyon's own rule, quoted verbatim -- this is ceyx's copy of
the same discipline, not a coincidence of naming).

Frozen CLI surface (workflows depend on these exact strings --
docs/logs/2026-09-13/pyci-plan.md WI-1):

    python3 native/scripts/ci.py selftest
    python3 native/scripts/ci.py verify-artifact   --platform linux|windows [--arch A]
    python3 native/scripts/ci.py assert-pe-machine --platform windows --arch A --artifact-dir D
    python3 native/scripts/ci.py verify-artifact   --platform macos --arch A --dylib-path D
    python3 native/scripts/ci.py import-closure    --platform P
    python3 native/scripts/ci.py min-runtime       --platform P [--arch A]
    python3 native/scripts/ci.py assert-exports    --platform linux|windows [--arch A]
    python3 native/scripts/ci.py assert-exports    --platform macos --arch A --dylib-path D
    python3 native/scripts/ci.py assert-exports    --platform android --artifact-dir D --ndk-home H
    python3 native/scripts/ci.py assert-no-avx512  --platform P   (android: --arch x86_64 --artifact-dir D --ndk-home H)
    python3 native/scripts/ci.py assert-orientation --platform P
    python3 native/scripts/ci.py codec-probe       --platform P --workspace W [--dist-dir D]   (--dist-dir: macos|windows)
    python3 native/scripts/ci.py capability-vector --platform P --kind codec|build [--source probe|configure-log]
    python3 native/scripts/ci.py assert-configure-log --log-path F --pattern R --label L --error E [--marker NAME]
    python3 native/scripts/ci.py assert-staged-companions --platform macos --arch A --dylib-path D --artifact-dir T
    python3 native/scripts/ci.py stage             --platform linux --artifact-dir D --native-dir N
    python3 native/scripts/ci.py stage             --platform windows|android --artifact-dir D --source-dir S
    python3 native/scripts/ci.py stage             --platform macos --artifact-dir D --dylib-path P
    python3 native/scripts/ci.py assert-staged-group --platform linux|windows|android --artifact-dir D
    python3 native/scripts/ci.py dt-needed         --platform linux --artifact-dir D --runner-temp T
    python3 native/scripts/ci.py dt-needed         --platform android --artifact-dir D --runner-temp T --ndk-home H [--build-log L]
    python3 native/scripts/ci.py vcpkg-baseline    --github-env PATH
    python3 native/scripts/ci.py vcpkg-bootstrap   --baseline SHA --runner-temp T
    python3 native/scripts/ci.py vcpkg-install     --triplet T --workspace W --runner-temp T [--feature F ...]
    python3 native/scripts/ci.py assert-vcpkg-artefacts --platform linux --triplet T --runner-temp T
    python3 native/scripts/ci.py assert-vcpkg-artefacts --platform macos --triplet T --runner-temp T --arch-tag A
    python3 native/scripts/ci.py verify-interpreter --forbid-hostedtoolcache
    python3 native/scripts/ci.py ensure-cmake      --min 3.28
    python3 native/scripts/ci.py build-zlib        --version 1.4 --workspace W
    python3 native/scripts/ci.py verify-vulkan-lib [--vulkan-sdk PATH]
    python3 native/scripts/ci.py assert-vs-component --component ID
    python3 native/scripts/ci.py cross-stage1-windows --build-dir D --aot-target T

Extended by WI-29/WI-30 (push 8b, the dist-workflow python-ization -- user
ruling P-3=(a)): dispatch wiring for both `dist_build.py` and `vcpkg.py`
lands in one commit (ci.py has exactly one owner at a time per push --
lead9-pyci-opus ruling), both modules' own functions unchanged.

    python3 native/scripts/ci.py dist-build --component {heif-stack,jxl-stack,webp-stack,libomp-stack,libjxl,libwebp} --platform android|windows|macos --arch A --dist D [--android-ndk H] --rc-marker TOKEN
    python3 native/scripts/ci.py dist-list  --dist D
    python3 native/scripts/ci.py provision ninja
    python3 native/scripts/ci.py provision apt --packages P [P ...]
    python3 native/scripts/ci.py provision locate-clang-cl [--github-path PATH]
    python3 native/scripts/ci.py provision llvm --runner-temp D --github-path PATH
    python3 native/scripts/ci.py provision git-safe-directory --workspace D
    python3 native/scripts/ci.py vcpkg baseline --manifest F --github-env PATH
    python3 native/scripts/ci.py vcpkg bootstrap --root D --baseline SHA
    python3 native/scripts/ci.py vcpkg install --manifest-root D --install-root D --triplet T [--feature F ...] --rc-marker TOKEN
    python3 native/scripts/ci.py vcpkg assert-aom-artifact --prefix D
    python3 native/scripts/ci.py vcpkg export-prefix --prefix D --github-env PATH

Local-only pre-push gate (user ruling 2026-10-03; never referenced by a
workflow -- the gate's own policy step fails if one does):

    python3 native/scripts/ci.py prepush [--log F] [--scratch D] [--keep-scratch] [--step S ...] [--list]

`provision ninja`/`provision apt`/`dist-list` emit NO markers (ledger
enumeration confirmed the pre-migration steps they replace emit none --
tightening a migration's marker surface is as much a regression as
loosening it). `provision locate-clang-cl` is the only CLI path to
`windows_toolchain.locate_clang_cl()` (the flat `locate-clang-cl` alias
was removed 2026-10-02, refactor T5). `vcpkg`
is a distinct top-level group from the flat `vcpkg-baseline`/
`vcpkg-bootstrap`/`vcpkg-install` commands above: those three dispatch to
`provision.py`'s Linux/macOS (`.sh`) functions; `vcpkg <verb>` dispatches
to `vcpkg.py`'s Windows-dist-only (`.bat`/`.exe`) functions -- same verb
names, deliberately different modules (see `vcpkg.py`'s own docstring).

`--platform` is always explicit and never inferred from the host OS.
`--arch` is required iff `targets.spec(platform)["requires_arch"]` is True
(C-G9: macOS and windows yes -- windows since the windows-arm64 leg,
2026-09-30 -- everything else is an argparse error if `--arch` is passed at
all).
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

# Repo root is derived from this script's own on-disk location, never from
# the invocation cwd -- this file lives at native/scripts/ci.py.
REPO_ROOT = Path(__file__).resolve().parent.parent.parent

sys.path.insert(0, str(REPO_ROOT / "native" / "scripts"))

# Subcommands that take --platform, in the order they appear in the frozen
# surface above. Each maps to the (module, arch-requirement) it will
# dispatch to; a platform with no handler returns via
# _no_handler_for_platform().
_PLATFORM_COMMANDS = (
    "verify-artifact",
    "assert-pe-machine",
    "import-closure",
    "min-runtime",
    "assert-exports",
    "assert-no-avx512",
    "assert-orientation",
    "codec-probe",
    "capability-vector",
    "assert-staged-companions",
    "stage",
    "assert-staged-group",
    "dt-needed",
    "assert-vcpkg-artefacts",
)

# The three platforms `codec-probe` supports, PERMANENTLY -- android has no
# `probe_codecs` step at all (codec_probe.py docstring; plan WI-13's
# negative-space AC), unlike `_linux_only_commands` in dispatch() below,
# which names platforms whose twin modules simply have not landed YET and
# is expected to shrink as later pushes add them. This set is not expected
# to ever change: there is no android twin scheduled, and there never will
# be one to schedule.
_CODEC_PROBE_PLATFORMS = frozenset({"linux", "macos", "windows"})

# Same PERMANENT shape as `_CODEC_PROBE_PLATFORMS`: android has no
# capability-vector leg at all (capability.py's own docstring --
# android_build.yml:216's S-E2 step is a single `echo` SKIP line, not a
# `codec_capability_probe.py` call), verified by two independent greps
# before capability.py was written. There is no android twin scheduled,
# ever -- do not merge this with `_linux_only_commands` below.
_CAPABILITY_VECTOR_PLATFORMS = frozenset({"linux", "macos", "windows"})

# Subcommands that never take --platform at all.
_PLATFORMLESS_COMMANDS = (
    "selftest",
    "assert-configure-log",
    "vcpkg-baseline",
    "vcpkg-bootstrap",
    "vcpkg-install",
    "verify-interpreter",
    "ensure-cmake",
    "build-zlib",
    "verify-vulkan-lib",
    "assert-vs-component",
    "cross-stage1-windows",
    "dist-build",
    "dist-list",
    "provision",
    "vcpkg",
)


def _requires_arch(platform: str) -> bool:
    import ci.targets as targets

    return bool(targets.spec(platform).get("requires_arch", False))


def _enforce_arch_requirement(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """C-G9, enforced post-parse: --arch is required for a platform that
    needs it, and rejected for one that doesn't. Applied to every command
    carrying both --platform and --arch. `parser.error()` prints usage and
    calls `sys.exit(2)`, matching argparse's own native validation-failure
    shape.

    Applicability is tested by PRESENCE of the `--arch` attribute
    (`"arch" not in vars(args)`), not by its VALUE being `None` --
    `getattr(args, "arch", None) is None` cannot distinguish "this command's
    parser never defined --arch at all" (codec-probe: no --arch parameter
    exists, C-G9 never applies) from "this command's parser defined --arch
    and the caller omitted it" (min-runtime on macOS: that IS the violation
    C-G9 exists to catch). Collapsing those two cases is exactly what made
    `codec-probe --platform macos` demand a flag the module has no
    parameter for -- a value-based check cannot see the difference; a
    presence check can.
    """
    if not hasattr(args, "platform") or "arch" not in vars(args):
        return
    requires = _requires_arch(args.platform)
    arch = args.arch
    if requires and arch is None:
        parser.error(f"--arch is required for --platform {args.platform!r}")
    if not requires and arch is not None:
        parser.error(f"--arch is not accepted for --platform {args.platform!r}")


def _enforce_orientation_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """assert-orientation only: --dylib-path is required for --platform
    macos and rejected elsewhere; --artifact-dir/--ndk-home are required
    together for --platform android and rejected elsewhere. Same
    reject-don't-silently-ignore posture as C-G9's --arch handling --
    the module (orientation.py) already refuses to run with a missing
    required parameter (ValueError), so the CLI refusing a WRONG one is
    the same discipline applied on the way in."""
    if args.command != "assert-orientation":
        return
    platform = args.platform
    dylib_path = args.dylib_path
    artifact_dir = args.artifact_dir
    ndk_home = args.ndk_home

    if platform == "macos":
        if dylib_path is None:
            parser.error("--dylib-path is required for --platform macos")
        if artifact_dir is not None or ndk_home is not None:
            parser.error("--artifact-dir/--ndk-home are not accepted for --platform macos")
    elif platform == "android":
        if artifact_dir is None or ndk_home is None:
            parser.error("--artifact-dir and --ndk-home are both required for --platform android")
        if dylib_path is not None:
            parser.error("--dylib-path is not accepted for --platform android")
    else:
        if dylib_path is not None or artifact_dir is not None or ndk_home is not None:
            parser.error(
                f"--dylib-path/--artifact-dir/--ndk-home are not accepted for --platform {platform!r}"
            )


def _enforce_codec_probe_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """codec-probe only: --dist-dir is required for --platform macos
    (its HEIF dist is a per-arch matrix value, workflow context rather
    than a platform fact -- codec_probe.py's own docstring) and rejected
    everywhere else. Same reject-don't-silently-ignore posture as C-G9's
    --arch and _enforce_orientation_flags's per-platform flags: an
    optional-but-unenforced flag would accept a workflow typo/copy-paste
    (e.g. --dist-dir passed to the linux leg) and silently do nothing,
    giving the caller zero signal. codec_probe.codec_probe() itself
    already validates this exact rule in both directions (see
    `_validate_dist_dir` there), so this is a second, earlier rejection
    point -- an argparse usage error instead of a gate failure -- not a
    redundant one; both stay."""
    if args.command != "codec-probe":
        return
    platform = args.platform
    dist_dir = args.dist_dir

    if _requires_arch(platform):
        if dist_dir is None:
            parser.error(f"--dist-dir is required for --platform {platform}")
    elif dist_dir is not None:
        parser.error(f"--dist-dir is not accepted for --platform {platform!r}")


def _enforce_capability_vector_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """capability-vector only: `--source configure-log` is accepted ONLY
    for `--platform macos` (the cross leg -- capability.py's own
    docstring/ValueError), and rejects `--dylib-path`/`--json-out` with it
    (the cross leg's configure-log check writes no JSON and needs no
    dylib path at all). `--source probe` (the default) requires
    `--dylib-path` for macOS (its `artifact_path` is `None` in targets.py,
    mirroring orientation.py's macOS shape) and rejects it for every other
    platform. Same reject-not-ignore posture as C-G9/_enforce_orientation_
    flags/_enforce_codec_probe_flags: capability.capability_vector() itself
    already raises ValueError on each of these, so this is an earlier,
    cleaner argparse-layer rejection -- not a redundant one, both stay.
    Deliberately does NOT enforce `--platform` itself (android's permanent
    exclusion is handled in dispatch(), mirroring `_CODEC_PROBE_PLATFORMS`,
    not here -- this function only concerns the source/dylib-path/json-out
    combination, which is orthogonal to which platforms exist at all)."""
    if args.command != "capability-vector":
        return
    platform = args.platform
    source = args.source
    dylib_path = args.dylib_path
    json_out = args.json_out

    if source == "configure-log":
        if platform != "macos":
            parser.error("--source configure-log is only accepted for --platform macos")
        if dylib_path is not None:
            parser.error("--dylib-path is not accepted with --source configure-log")
        if json_out is not None:
            parser.error("--json-out is not accepted with --source configure-log")
    else:  # source == "probe" (the default)
        if platform == "macos":
            if dylib_path is None:
                parser.error("--dylib-path is required for --platform macos --source probe")
        elif dylib_path is not None:
            parser.error(f"--dylib-path is not accepted for --platform {platform!r}")


def _enforce_stage_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """`stage` only: each platform names its own source-location flag, and
    every other platform's flag is REJECTED (same reject-not-ignore posture
    as every other per-platform flag set above) -- linux's `--native-dir`
    resolves via `ci/stage.py`'s original `stage()` (still reads
    `targets.spec("linux")["dist_dir"]`); windows/android's `--source-dir`
    and macos's `--dylib-path` are workflow context `stage.py` cannot know
    (R5 -- see stage.py's own module docstring for exactly what path each
    platform's real workflow step supplies today)."""
    if args.command != "stage":
        return
    platform = args.platform
    native_dir = args.native_dir
    source_dir = args.source_dir
    dylib_path = args.dylib_path

    if platform == "linux":
        if native_dir is None:
            parser.error("--native-dir is required for --platform linux")
        if source_dir is not None or dylib_path is not None:
            parser.error("--source-dir/--dylib-path are not accepted for --platform linux")
    elif platform in ("windows", "android"):
        if source_dir is None:
            parser.error(f"--source-dir is required for --platform {platform!r}")
        if native_dir is not None or dylib_path is not None:
            parser.error(
                f"--native-dir/--dylib-path are not accepted for --platform {platform!r}"
            )
    elif platform == "macos":
        if dylib_path is None:
            parser.error("--dylib-path is required for --platform macos")
        if native_dir is not None or source_dir is not None:
            parser.error("--native-dir/--source-dir are not accepted for --platform macos")


def _enforce_dt_needed_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """`dt-needed` only: `--ndk-home`/`--build-log` are android-only
    (`ci/dt_needed.py`'s `dt_needed()` keyword-only params; no windows/macOS
    branch exists there on purpose, neither platform has a DT_NEEDED step
    today). Same reject-not-ignore posture as every other per-platform flag
    set above."""
    if args.command != "dt-needed":
        return
    platform = args.platform
    if platform == "android":
        if args.ndk_home is None:
            parser.error("--ndk-home is required for --platform android")
    else:
        if args.ndk_home is not None or args.build_log is not None:
            parser.error(
                f"--ndk-home/--build-log are not accepted for --platform {platform!r}"
            )


def _enforce_import_closure_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """`import-closure` only: `--artifact-dir`/`--ndk-home` are required
    together for android (workflow context `ci/verify_artifact.py`'s
    `import_closure()` cannot know -- R5, same posture as `assert-exports`'
    android flags) and rejected for every other platform, including linux and
    windows (both resolve everything from `targets.py`). macOS is not accepted
    at all here -- see `_IMPORT_CLOSURE_PLATFORMS` in `dispatch()`."""
    if args.command != "import-closure":
        return
    platform = args.platform
    artifact_dir = args.artifact_dir
    ndk_home = args.ndk_home

    if platform == "android":
        if artifact_dir is None or ndk_home is None:
            parser.error("--artifact-dir and --ndk-home are both required for --platform android")
    else:
        if artifact_dir is not None or ndk_home is not None:
            parser.error(
                f"--artifact-dir/--ndk-home are not accepted for --platform {platform!r}"
            )


def _enforce_assert_exports_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """`assert-exports` only: `--dylib-path` is macOS-only, `--artifact-dir`/
    `--ndk-home` are required together for android, same reject-not-ignore
    posture as `_enforce_orientation_flags` (the module's own `assert_exports()`
    already raises `ValueError` on a missing per-platform-required one)."""
    if args.command != "assert-exports":
        return
    platform = args.platform
    dylib_path = args.dylib_path
    artifact_dir = args.artifact_dir
    ndk_home = args.ndk_home

    if platform == "macos":
        if dylib_path is None:
            parser.error("--dylib-path is required for --platform macos")
        if artifact_dir is not None or ndk_home is not None:
            parser.error("--artifact-dir/--ndk-home are not accepted for --platform macos")
    elif platform == "android":
        if artifact_dir is None or ndk_home is None:
            parser.error("--artifact-dir and --ndk-home are both required for --platform android")
        if dylib_path is not None:
            parser.error("--dylib-path is not accepted for --platform android")
    else:
        if dylib_path is not None or artifact_dir is not None or ndk_home is not None:
            parser.error(
                f"--dylib-path/--artifact-dir/--ndk-home are not accepted for --platform {platform!r}"
            )


def _enforce_verify_artifact_flags(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """`verify-artifact` only: `--dylib-path` is macOS-only (its
    `artifact_path` is `None` in targets.py), same reject-not-ignore
    posture as every other per-platform flag set above."""
    if args.command != "verify-artifact":
        return
    if args.platform == "macos":
        if args.dylib_path is None:
            parser.error("--dylib-path is required for --platform macos")
    elif args.dylib_path is not None:
        parser.error(f"--dylib-path is not accepted for --platform {args.platform!r}")


def _add_platform_command(sub, name: str, help_text: str, extra=None, with_arch: bool = True):
    sp = sub.add_parser(name, help=help_text)
    sp.add_argument("--platform", required=True)
    if with_arch:
        sp.add_argument("--arch", default=None)
    if extra:
        extra(sp)
    return sp


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="ci.py", description="ceyx unified CI entry point")
    sub = p.add_subparsers(dest="command")

    sub.add_parser("selftest", help="run native/scripts/ci/tests/ in-process")

    # Phase 1 (four-phase CI migration): the repo-static guard block, run
    # identically on a laptop and on a runner inside one digest-pinned
    # container. `--docker` renders AND executes the pinned `docker run`;
    # the local gate and the build.yml step both invoke exactly that, so the
    # command string comes from one renderer instead of being maintained in
    # two places that a reader has to diff by eye. `--in-container` is what
    # the rendered command invokes inside the container, and is also the
    # no-flag host behaviour. See native/scripts/ci/guards.py's docstring
    # for the single-source argument and for the one field (the bind-mount
    # source path) that is host-dependent by nature.
    g = sub.add_parser("guards", help="repo-static guard block (Phase 1)")
    g_mode = g.add_mutually_exclusive_group()
    g_mode.add_argument(
        "--docker",
        action="store_true",
        help="render + run the digest-pinned container (the gate entry point)",
    )
    g_mode.add_argument(
        "--in-container",
        action="store_true",
        help="run the guards directly (what --docker invokes inside the container)",
    )

    # Phase 2 of the four-phase CI migration. `--check` is the CI mode: it
    # renders every workflow in workflow_render.RENDERED and asserts the
    # output is byte-identical to the committed file, which is what lets the
    # synchronizer guards be deleted -- a generator's output cannot drift
    # from its own input. With no flag it WRITES the rendered files.
    #
    # `--check` alone is deliberately NOT the whole acceptance. A renderer
    # that silently drops a step still satisfies byte-identity once its own
    # output is committed: the assertion is satisfied by the very file that
    # lost the step. `--step-names` prints the committed-vs-rendered step
    # NAME diff, in both directions and in order, which is the check that
    # sees that loss. Neither subsumes the other -- byte-identity also
    # catches degradation INSIDE a step body (a hyphenated job id under dot
    # syntax parses as subtraction and silently yields an empty string),
    # which a name diff structurally cannot see. Keep both.
    rw = sub.add_parser(
        "render-workflows", help="render .github/workflows from targets.py (Phase 2)"
    )
    rw_mode = rw.add_mutually_exclusive_group()
    rw_mode.add_argument(
        "--check",
        action="store_true",
        help="assert rendered == committed; write nothing (the CI mode)",
    )
    rw_mode.add_argument(
        "--step-names",
        action="store_true",
        help="print the committed-vs-rendered step NAME diff, both directions",
    )

    def _verify_artifact_extra(sp):
        # macOS-only: its dylib has no static `targets.py` path (two
        # per-arch matrix legs), same shape as assert-orientation/
        # assert-exports's macOS flag. Enforced post-parse by
        # `_enforce_verify_artifact_flags`.
        sp.add_argument("--dylib-path", default=None)

    _add_platform_command(
        sub, "verify-artifact", "run the artifact verification suite", _verify_artifact_extra
    )
    def _import_closure_extra(sp):
        # android-only (R5): the decoder's location under an already-staged
        # artifact dir and the NDK's llvm-readelf path are workflow context
        # `ci/verify_artifact.py` cannot know; linux resolves both from
        # `targets.py` internally. Enforced post-parse by
        # `_enforce_import_closure_flags`.
        sp.add_argument("--artifact-dir", default=None)
        sp.add_argument("--ndk-home", default=None)

    _add_platform_command(
        sub, "import-closure", "assert the import-closure gate", _import_closure_extra
    )

    def _pe_machine_extra(sp):
        sp.add_argument("--artifact-dir", required=True)

    _add_platform_command(
        sub, "assert-pe-machine", "assert every staged DLL's COFF machine type (AC-C2)",
        _pe_machine_extra,
    )
    _add_platform_command(sub, "min-runtime", "assert min-runtime drift")
    def _assert_exports_extra(sp):
        # Platform-specific, same reject-not-ignore posture as
        # assert-orientation's --dylib-path/--artifact-dir/--ndk-home:
        # macOS's dylib and android's artifact-dir/NDK are workflow context
        # `verify_artifact.py` cannot know (R5). Enforced post-parse by
        # `_enforce_assert_exports_flags`.
        sp.add_argument("--dylib-path", default=None)
        sp.add_argument("--artifact-dir", default=None)
        sp.add_argument("--ndk-home", default=None)

    _add_platform_command(
        sub, "assert-exports", "assert exported FFI symbols", _assert_exports_extra
    )
    def _assert_no_avx512_extra(sp):
        # android only: the staged decoder's directory and the NDK whose
        # llvm-objdump disassembles it (workflow context, same as assert-exports).
        sp.add_argument("--artifact-dir", default=None)
        sp.add_argument("--ndk-home", default=None)

    _add_platform_command(
        sub, "assert-no-avx512", "assert no AVX-512 codepath", _assert_no_avx512_extra
    )

    def _orientation_extra(sp):
        # Platform-specific, not global: --dylib-path is macOS-only,
        # --artifact-dir/--ndk-home are android-only. All three are
        # optional at the argparse level and enforced post-parse by
        # _enforce_orientation_flags() (same pattern as C-G9's --arch),
        # because orientation.assert_orientation() itself raises
        # ValueError on a missing per-platform-required one rather than
        # silently doing nothing -- a flag accepted-and-ignored on the
        # wrong platform would give a caller no signal that it did
        # nothing, so wrong-platform flags are REJECTED, not ignored.
        sp.add_argument("--dylib-path", default=None)
        sp.add_argument("--artifact-dir", default=None)
        sp.add_argument("--ndk-home", default=None)

    _add_platform_command(
        sub, "assert-orientation", "assert orientation capability", _orientation_extra
    )

    def _codec_probe_extra(sp):
        # macOS-only: its HEIF dist directory is a per-arch matrix value
        # (workflow context, not a platform fact -- codec_probe.py's own
        # docstring, divergence 1), so it cannot live in targets.py and is
        # passed in explicitly instead, exactly like android's --ndk-home
        # on assert-orientation. Optional at the argparse level and
        # enforced post-parse by _enforce_codec_probe_flags() (same
        # reject-not-ignore posture as C-G9/_enforce_orientation_flags):
        # codec_probe.codec_probe() itself already validates this in both
        # directions (ValueError-free, returns exit code 2 + report.error),
        # so the CLI layer applying the same check is a second, earlier
        # rejection point (an argparse usage error vs. a gate failure),
        # not a redundant one -- both stay.
        sp.add_argument("--workspace", required=True)
        sp.add_argument("--dist-dir", default=None)

    # codec-probe carries NO --arch at all (same shape as stage/dt-needed):
    # codec_probe.codec_probe() has no arch parameter, and the macOS
    # per-arch distinction lives entirely in --dist-dir (the workflow's own
    # matrix value), not in an --arch flag C-G9 would otherwise enforce.
    _add_platform_command(
        sub, "codec-probe", "run the functional codec probe", _codec_probe_extra, with_arch=False
    )

    def _capability_vector_extra(sp):
        # `--dylib-path`: macOS-only (source=probe), same shape as
        # assert-orientation's macOS flag -- macOS's `artifact_path` is
        # `None` in targets.py (two per-arch matrix legs), so the caller
        # passes the real path in. `--expect`/`--expect-cap`: repeatable,
        # forwarded to codec_capability_probe.py verbatim (C-G18: these
        # tokens stay in YAML so render_expectations.py's step_anchor scan
        # can attribute them to the calling step). `--json-out`: present
        # on macOS-native/windows callers, absent on linux (capability.py
        # docstring divergence 1) -- optional here, not a targets.py fact.
        sp.add_argument("--dylib-path", default=None)
        sp.add_argument("--expect", action="append", default=[])
        sp.add_argument("--expect-cap", action="append", default=[])
        sp.add_argument("--json-out", default=None)
        sp.add_argument("--workspace", default=".")
        sp.add_argument("--log-path", default="cross_stage2_build.log")

    # capability-vector carries NO --arch (same shape as codec-probe):
    # capability.capability_vector() has no `arch` parameter at all (WI-16a
    # R2, commit 36ceb53c deleted it -- an earlier revision offered it "for
    # CLI-shape uniformity, unused by the module", which was itself the
    # accept-and-ignore posture rejected for codec-probe's --dist-dir, and
    # was corrected rather than kept once flagged).
    cv = _add_platform_command(
        sub,
        "capability-vector",
        "read/derive the codec or build capability vector",
        _capability_vector_extra,
        with_arch=False,
    )
    cv.add_argument("--kind", required=True, choices=["codec", "build"])
    cv.add_argument("--source", default="probe", choices=["probe", "configure-log"])

    def _staged_companions_extra(sp):
        sp.add_argument("--dylib-path", required=True)
        sp.add_argument("--artifact-dir", required=True)

    _add_platform_command(
        sub,
        "assert-staged-companions",
        "assert the macOS staged companion dylibs (arch + reachability + rpath)",
        _staged_companions_extra,
    )

    def _stage_extra(sp):
        sp.add_argument("--artifact-dir", required=True)
        # Platform-specific source args, enforced post-parse by
        # `_enforce_stage_flags` (same reject-not-ignore posture as every
        # other per-platform flag set in this file): linux's `--native-dir`
        # is `native/build-linux`-shaped (ci/stage.py's original `stage()`,
        # still reads `targets.spec("linux")["dist_dir"]` under the hood).
        # windows/android's `--source-dir` and macos's `--dylib-path` are
        # workflow context stage.py cannot know (R5) -- ported verbatim from
        # stage.py's own module docstring: windows is
        # `native/build-windows`, android is
        # `${NATIVE_DIR}/build-android/android-arm64`, macos is
        # `dirname($DYLIB)`, all resolved by the CALLER, never by this CLI.
        sp.add_argument("--native-dir", default=None)
        sp.add_argument("--source-dir", default=None)
        sp.add_argument("--dylib-path", default=None)

    def _staged_group_extra(sp):
        sp.add_argument("--artifact-dir", required=True)

    def _dt_needed_extra(sp):
        sp.add_argument("--artifact-dir", required=True)
        sp.add_argument("--runner-temp", required=True)
        # android-only (ci/dt_needed.py's `dt_needed()` keyword-only params);
        # enforced post-parse by `_enforce_dt_needed_flags`.
        sp.add_argument("--ndk-home", default=None)
        sp.add_argument("--build-log", default=None)

    _add_platform_command(sub, "stage", "stage the built artifact + companions", _stage_extra)
    _add_platform_command(
        sub, "assert-staged-group", "assert the staged atomic group", _staged_group_extra
    )
    _add_platform_command(
        sub, "dt-needed", "assert the DT_NEEDED import closure", _dt_needed_extra
    )
    def _assert_vcpkg_artefacts_extra(sp):
        # Workflow context (R13), not targets.py facts: the triplet is a
        # matrix value and $RUNNER_TEMP is a runner-supplied path.
        # --arch-tag (macOS only, NOT the --arch dropped from this command
        # earlier -- different name, different semantics): the value comes
        # from matrix.arch_tag for provision.py's macOS lipo comparison.
        # Optional at the argparse level; provision._assert_vcpkg_artefacts_
        # macos() itself raises if it's missing on macOS -- no default is
        # added here that would reintroduce the silent-skip this command
        # was built to avoid.
        sp.add_argument("--triplet", required=True)
        sp.add_argument("--runner-temp", required=True)
        sp.add_argument("--arch-tag", default=None)

    _add_platform_command(
        sub,
        "assert-vcpkg-artefacts",
        "assert vcpkg produced artefacts",
        _assert_vcpkg_artefacts_extra,
        with_arch=False,
    )

    acl = sub.add_parser(
        "assert-configure-log",
        help="assert a literal/pattern line is present in a build configure log",
    )
    acl.add_argument("--log-path", required=True)
    acl.add_argument("--pattern", required=True)
    acl.add_argument("--label", required=True)
    acl.add_argument("--error", required=True)
    acl.add_argument("--marker", default=None)

    vb = sub.add_parser("vcpkg-baseline", help="resolve and export the vcpkg baseline")
    vb.add_argument("--github-env", required=True)

    vboot = sub.add_parser("vcpkg-bootstrap", help="bootstrap vcpkg at a pinned baseline")
    vboot.add_argument("--baseline", required=True)
    vboot.add_argument("--runner-temp", required=True)

    vi = sub.add_parser("vcpkg-install", help="vcpkg install for a triplet")
    vi.add_argument("--triplet", required=True)
    vi.add_argument("--workspace", required=True)
    vi.add_argument("--runner-temp", required=True)
    vi.add_argument("--feature", action="append", default=[])

    vint = sub.add_parser("verify-interpreter", help="refuse a hostedtoolcache interpreter")
    vint.add_argument("--forbid-hostedtoolcache", action="store_true")

    ec = sub.add_parser("ensure-cmake", help="assert a minimum CMake version")
    ec.add_argument("--min", required=True)

    bz = sub.add_parser("build-zlib", help="build zlib from a pinned, checksummed tarball")
    bz.add_argument("--version", required=True)
    bz.add_argument("--workspace", required=True)

    vvl = sub.add_parser("verify-vulkan-lib", help="assert vulkan-1.lib is present under VULKAN_SDK")
    vvl.add_argument("--vulkan-sdk", default="")

    # windows-arm64 leg (R-9).
    avc = sub.add_parser("assert-vs-component", help="assert a Visual Studio component is installed (vswhere)")
    avc.add_argument("--component", required=True)
    cs1 = sub.add_parser(
        "cross-stage1-windows",
        help="Windows arm64 cross stage 1: x86_64 Halide generators -> AOT for --aot-target",
    )
    cs1.add_argument("--build-dir", required=True)
    cs1.add_argument("--aot-target", required=True)

    # WI-29 (push 8b): the carrier invocation and dist listing shared by
    # all six *_dist_*.yml workflows.
    db = sub.add_parser(
        "dist-build", help="invoke build_deps.py's build carrier for a dist workflow (WI-29)"
    )
    db.add_argument(
        "--component", required=True,
        choices=["heif-stack", "jxl-stack", "webp-stack", "libomp-stack", "libjxl", "libwebp"],
    )
    db.add_argument("--platform", required=True, choices=["android", "windows", "macos"])
    db.add_argument("--arch", required=True)
    db.add_argument("--dist", required=True)
    db.add_argument("--android-ndk", default=None)
    db.add_argument("--rc-marker", required=True)

    dl = sub.add_parser(
        "dist-list", help="list a dist tree, sorted and unfiltered (find|sort replacement, WI-29)"
    )
    dl.add_argument("--dist", required=True)

    # `provision <verb>`: WI-29's Ninja/apt bodies (new -- no prior
    # migration anywhere) plus the only CLI path to WI-24's already-ported
    # `locate_clang_cl` (the dist Windows twins and windows_build.yml reuse
    # it rather than gaining a duplicate implementation; the flat alias was
    # removed 2026-10-02, refactor T5).
    prov = sub.add_parser("provision", help="toolchain provisioning shared by dist carriers (WI-29)")
    prov_sub = prov.add_subparsers(dest="provision_command")
    prov_sub.add_parser("ninja", help="pip-install ninja, print its version (emits no marker)")
    prov_apt = prov_sub.add_parser("apt", help="apt-get update + install a package list (emits no marker)")
    prov_apt.add_argument("--packages", nargs="+", required=True)
    prov_locate = prov_sub.add_parser("locate-clang-cl", help="reuses windows_toolchain.locate_clang_cl")
    prov_locate.add_argument("--github-path", default=None)
    prov_llvm = prov_sub.add_parser("llvm", help="install the pinned LLVM release (windows_toolchain.install_llvm)")
    prov_llvm.add_argument("--runner-temp", required=True)
    prov_llvm.add_argument("--github-path", required=True)
    prov_safe = prov_sub.add_parser("git-safe-directory", help="mark the checkout safe for git run as another uid (containers)")
    prov_safe.add_argument("--workspace", required=True)

    # `vcpkg <verb>`: WI-30's five Windows HEIF-dist steps. A distinct
    # top-level group from the flat `vcpkg-baseline`/`vcpkg-bootstrap`/
    # `vcpkg-install` commands above -- those dispatch to provision.py's
    # Linux/macOS (.sh) functions, this dispatches to vcpkg.py's
    # Windows-dist-only (.bat/.exe) functions. Same verb names,
    # deliberately different modules (see vcpkg.py's module docstring).
    vcpkg_p = sub.add_parser("vcpkg", help="Windows HEIF-dist vcpkg steps (WI-30)")
    vcpkg_sub = vcpkg_p.add_subparsers(dest="vcpkg_command")

    vcb = vcpkg_sub.add_parser("baseline")
    vcb.add_argument("--manifest", required=True)
    vcb.add_argument("--github-env", required=True)

    vcboot = vcpkg_sub.add_parser("bootstrap")
    vcboot.add_argument("--root", required=True)
    vcboot.add_argument("--baseline", required=True)

    vcinst = vcpkg_sub.add_parser("install")
    vcinst.add_argument("--manifest-root", required=True)
    vcinst.add_argument("--install-root", required=True)
    vcinst.add_argument("--triplet", required=True)
    vcinst.add_argument("--feature", action="append", default=[])
    vcinst.add_argument("--rc-marker", required=True)

    vcaom = vcpkg_sub.add_parser("assert-aom-artifact")
    vcaom.add_argument("--prefix", required=True)

    vcexp = vcpkg_sub.add_parser("export-prefix")
    vcexp.add_argument("--prefix", required=True)
    vcexp.add_argument("--github-env", required=True)

    # LOCAL-ONLY merged pre-push gate (user ruling 2026-10-03): fresh clone
    # + CI-equivalent steps + test suites. Lives in native/scripts/prepush.py,
    # outside this package, because it runs tests and native/scripts/ci/ is
    # check_no_test_execution_in_ci's scan root. Never wired into a workflow.
    import prepush

    prepush.add_arguments(
        sub.add_parser("prepush", help="local pre-push gate: fresh clone, CI steps + test suites")
    )

    return p


def _no_handler_for_platform(name: str) -> int:
    print(f"::error::subcommand '{name}' has no handler for this invocation", file=sys.stderr)
    return 2


def dispatch(args: argparse.Namespace) -> int:
    if args.command == "selftest":
        return _selftest()
    if args.command == "guards":
        import ci.guards as guards

        # `--docker` renders + runs the pinned container; anything else
        # (`--in-container`, or no flag at all) runs the guards right here.
        # Deliberately not three behaviours: the in-container path and the
        # bare-host path must be the SAME code, or the container stops being
        # evidence about what CI will do.
        return guards.run_in_docker() if args.docker else guards.run_checks()
    if args.command == "prepush":
        import prepush

        return prepush.main(args)
    if args.command == "render-workflows":
        import ci.workflow_render as wr

        repo = Path(__file__).resolve().parents[2]
        wf = repo / ".github" / "workflows"
        rendered = wr.render_all()

        if args.step_names:
            # Names only, never counts: a count cannot say WHICH step left.
            bad = 0
            for name, text in rendered.items():
                committed = wr.step_names((wf / name).read_text())
                produced = wr.step_names(text)
                missing = [n for n in committed if n not in produced]
                added = [n for n in produced if n not in committed]
                print(f"STEP_NAMES {name}")
                for n in committed:
                    print(f"  committed: {n}")
                print(f"  MISSING_FROM_RENDERED: {missing if missing else 'NONE'}")
                print(f"  ADDED_IN_RENDERED:     {added if added else 'NONE'}")
                if missing or added or committed != produced:
                    bad += 1
            print(f"RENDER_STEP_NAMES_RESULT={'FAIL' if bad else 'PASS'}")
            return 1 if bad else 0

        if args.check:
            bad = []
            for name, text in rendered.items():
                path = wf / name
                # A name in RENDERED with no committed file is a FAILURE, not
                # a skip: a check that quietly does nothing for an input it
                # cannot find reports the reassuring answer.
                if not path.exists():
                    print(f"RENDER_CHECK {name} MISSING_COMMITTED_FILE")
                    bad.append(name)
                elif path.read_text() != text:
                    print(f"RENDER_CHECK {name} DIFFERS")
                    bad.append(name)
                else:
                    print(f"RENDER_CHECK {name} IDENTICAL")
            print(f"RENDER_CHECK_RENDERED_SET={len(rendered)}")
            print(f"RENDER_CHECK_RESULT={'FAIL' if bad else 'PASS'}")
            return 1 if bad else 0

        for name, text in rendered.items():
            (wf / name).write_text(text)
            print(f"RENDER_WROTE {name}")
        return 0
    # WI-36 (pyci python-ization campaign): the `_linux_only_commands`
    # scaffold that used to live here is RETIRED, not merely emptied.
    # Push 3 (WI-7/WI-8) introduced it to wire seven commands for Linux
    # ONLY while their other legs' twins were still pending; each command
    # graduated out of the set as its own WI generalised its module
    # (`min-runtime`: push 6/WI-16b; `stage`/`assert-staged-group`/
    # `dt-needed`/`assert-exports`/`verify-artifact`: push 7/WI-22;
    # `import-closure`, its last occupant: push 8/WI-34, which gave it its
    # own explicit `_IMPORT_CLOSURE_PLATFORMS` allowlist below instead,
    # because windows/macOS's exclusion from import-closure is PERMANENT
    # (no PE parser, no DT_NEEDED-shaped step), not "not yet migrated" --
    # the same distinction `_CODEC_PROBE_PLATFORMS`/`_CAPABILITY_VECTOR_
    # PLATFORMS` already draw above. Confirmed dead before deletion (WI-36),
    # not merely emptied and left as inert scaffolding: the set had been an
    # empty literal, unconditionally False for every command, since WI-34;
    # a repo-wide grep for `_linux_only_commands` found the two lines
    # removed here as the ONLY live code reference -- every other hit
    # (this file's own historical comments elsewhere, allowlist.py:131's
    # BLOCKED-entry prose, windows_build.yml:491's comment) is prose describing the mechanism,
    # not a consumer of it, and none breaks by its removal.
    # `import-closure` (WI-34, push 8 follow-on): generalised to linux AND
    # android via the same caller-supplied-artifact-dir/ndk-home redesign
    # `stage.py` already went through (confirmed against the committed
    # `verify_artifact.import_closure()`, not a report that it was done --
    # P-10's own lesson). WINDOWS ADDED BY P-23, and the reason it was
    # excluded before did not survive being checked: this comment (and
    # `verify_artifact`'s docstring, and `windows_build.yml`'s step comment,
    # and the allowlist entry) all said "assert_import_closure.py has no PE
    # branch". It has had `parse_pe_dump()` since WI-4 (grep
    # `native/scripts/assert_import_closure.py` for that symbol) and the
    # windows step was already invoking it with `--format pe`; the real gap
    # was that `import_closure()` had no PE dump-CAPTURE leg. It has one now
    # (`verify_artifact._import_closure_windows()`), so the exclusion is gone
    # rather than weakened. This comment also used to cite a LINE NUMBER in
    # `allowlist.py` for that BLOCKED entry -- a line that did not exist, the
    # file being shorter than the number. Its replacement names no line on
    # purpose (this round retired four rotted line-number citations, one of
    # which rotted inside the same edit that wrote it): find the entry by
    # grepping `allowlist.py` for the step name it exempts. macOS has no
    # DT_NEEDED-shaped step in its YAML at all and stays out, permanently.
    # Same explicit-set-at-the-CLI-layer shape as `_DT_NEEDED_PLATFORMS`/
    # `_AVX512_PLATFORMS` below.
    _IMPORT_CLOSURE_PLATFORMS = frozenset({"linux", "android", "windows"})
    if args.command == "import-closure" and args.platform not in _IMPORT_CLOSURE_PLATFORMS:
        print(
            f"::error::import-closure has no --platform {args.platform!r} leg -- "
            "macOS has no DT_NEEDED-shaped step at all "
            "(permanent exclusion, not 'not yet migrated')",
            file=sys.stderr,
        )
        return 2
    # `assert-no-avx512`: the gate is about the x86-64 instruction set, so it
    # applies to every x86-64 artifact: linux and windows (built natively on a
    # GitHub runner, which can inherit the runner's ISA: the -march=native on
    # Windows came from RawSpeed3's CpuMarch.cmake under clang-cl and shipped
    # EVEX in v0.1.13/18/24/28) and android when the ABI is x86_64. macOS
    # (arm64/Metal) and android arm64-v8a stay out by architecture.
    if args.command == "assert-no-avx512":
        _AVX512_PLATFORMS = frozenset({"linux", "windows", "android"})
        if args.platform not in _AVX512_PLATFORMS:
            print(
                f"::error::assert-no-avx512 has no --platform {args.platform!r} leg -- this "
                "portable-baseline gate is meaningful only for x86-64 artifacts "
                "(linux, windows, android x86_64)",
                file=sys.stderr,
            )
            return 2
        if args.platform == "android" and args.arch != "x86_64":
            print(
                f"::error::assert-no-avx512 --platform android needs --arch x86_64, got "
                f"{args.arch!r}: the gate is x86-64 only and arm64-v8a is exempt by architecture",
                file=sys.stderr,
            )
            return 2
        if args.platform == "android" and (args.artifact_dir is None or args.ndk_home is None):
            print(
                "::error::assert-no-avx512 --platform android requires --artifact-dir and --ndk-home",
                file=sys.stderr,
            )
            return 2
        if args.platform != "android" and (args.artifact_dir is not None or args.ndk_home is not None):
            print(
                f"::error::--artifact-dir/--ndk-home are not accepted for --platform {args.platform!r}",
                file=sys.stderr,
            )
            return 2
    # `dt-needed` is explicitly narrowed to {linux, android} (not widened to
    # all four): impl-18 confirmed via `grep -l DT_NEEDED .github/workflows/
    # *.yml` that only linux_build.yml and android_build.yml have this step
    # at all -- windows/macOS are genuinely unsupported, not "not yet
    # migrated". `ci.dt_needed.dt_needed()` already returns rc=2 with a
    # clear message for any other platform, but the explicit set here (same
    # permanent-exclusion shape as `_CODEC_PROBE_PLATFORMS`) makes the
    # narrowing auditable at the CLI layer too, one step earlier -- R3's
    # pattern: narrow the gate, then prove the narrowing is narrow.
    _DT_NEEDED_PLATFORMS = frozenset({"linux", "android"})
    if args.command == "dt-needed" and args.platform not in _DT_NEEDED_PLATFORMS:
        print(
            f"::error::dt-needed has no --platform {args.platform!r} leg -- only linux and "
            "android have a DT_NEEDED step, permanently (confirmed via `grep -l DT_NEEDED "
            ".github/workflows/*.yml`)",
            file=sys.stderr,
        )
        return 2
    if args.command == "verify-artifact":
        import ci.verify_artifact as verify_artifact

        return verify_artifact.verify_artifact(
            args.platform, args.arch, dylib_path=args.dylib_path
        )
    if args.command == "import-closure":
        import ci.verify_artifact as verify_artifact

        return verify_artifact.import_closure(
            args.platform, args.arch, artifact_dir=args.artifact_dir, ndk_home=args.ndk_home
        )
    if args.command == "assert-pe-machine":
        import ci.verify_artifact as verify_artifact

        if args.platform != "windows":
            print(
                f"::error::assert-pe-machine has no --platform {args.platform!r} leg -- "
                "the COFF machine gate exists only for windows (PE) artifacts",
                file=sys.stderr,
            )
            return 2
        return verify_artifact.assert_pe_machine(args.platform, args.arch, args.artifact_dir)
    if args.command == "min-runtime":
        import ci.minruntime as minruntime

        return minruntime.min_runtime(args.platform, args.arch)
    if args.command == "assert-exports":
        import ci.verify_artifact as verify_artifact

        return verify_artifact.assert_exports(
            args.platform,
            args.arch,
            dylib_path=args.dylib_path,
            artifact_dir=args.artifact_dir,
            ndk_home=args.ndk_home,
        )
    if args.command == "assert-no-avx512":
        import ci.verify_artifact as verify_artifact

        return verify_artifact.assert_no_avx512(
            args.platform, artifact_dir=args.artifact_dir, ndk_home=args.ndk_home
        )
    if args.command == "assert-staged-companions":
        import ci.verify_artifact as verify_artifact

        return verify_artifact.verify_staged_companions(
            args.platform, args.dylib_path, args.artifact_dir, args.arch
        )
    if args.command == "stage":
        import ci.stage as stage

        if args.platform == "linux":
            return stage.stage(args.platform, args.artifact_dir, args.native_dir)
        if args.platform == "windows":
            return stage.stage_windows(args.source_dir, args.artifact_dir, args.arch)
        if args.platform == "android":
            return stage.stage_android(args.source_dir, args.artifact_dir)
        if args.platform == "macos":
            companions = stage.declared_companions("macos")
            return stage.stage_macos(args.dylib_path, companions, args.artifact_dir)
        return _no_handler_for_platform(args.command)
    if args.command == "assert-staged-group":
        import ci.stage as stage

        if args.platform == "linux":
            return stage.assert_staged_group(args.platform, args.artifact_dir)
        if args.platform == "windows":
            return stage.assert_staged_group_windows(args.artifact_dir, args.arch)
        if args.platform == "android":
            return stage.assert_staged_group_android(args.artifact_dir)
        # macos has no assert-staged-group step: its staged-group
        # verification is `assert-staged-companions` (verify_artifact.py),
        # not this command -- see verify_staged_companions()'s docstring.
        return _no_handler_for_platform(args.command)
    if args.command == "dt-needed":
        import ci.dt_needed as dt_needed

        kwargs = {}
        if args.ndk_home is not None:
            kwargs["ndk_home"] = args.ndk_home
        if args.build_log is not None:
            kwargs["build_log"] = args.build_log
        return dt_needed.dt_needed(args.platform, args.artifact_dir, args.runner_temp, **kwargs)
    if args.command == "assert-orientation":
        import ci.orientation as orientation

        return orientation.assert_orientation(
            args.platform,
            arch=args.arch,
            dylib_path=args.dylib_path,
            artifact_dir=args.artifact_dir,
            ndk_home=args.ndk_home,
        )
    if args.command == "codec-probe":
        # `_CODEC_PROBE_PLATFORMS` is a PERMANENT set, unlike
        # `_linux_only_commands` above: android is not a "not yet migrated"
        # gap awaiting a future twin -- it has no `probe_codecs` step at
        # all (codec_probe.py's own docstring; plan WI-13's negative-space
        # AC). Reusing `_linux_only_commands`'s scaffold-and-shrink shape
        # here would encode a lie a future reader could "fix" by building
        # an android leg that must never exist (the same stale-meaning
        # failure C-G6 warns against for orientation). The rejection
        # message below therefore does NOT say "not yet implemented".
        if args.platform not in _CODEC_PROBE_PLATFORMS:
            print(
                f"::error::codec-probe has no --platform {args.platform!r} leg -- "
                "android has no probe_codecs step to migrate, permanently "
                "(codec_probe.py docstring, plan WI-13 negative-space AC)",
                file=sys.stderr,
            )
            return 2
        import ci.codec_probe as codec_probe

        return codec_probe.codec_probe(args.platform, args.workspace, dist_dir=args.dist_dir)
    if args.command == "assert-configure-log":
        import ci.configure_log as configure_log

        return configure_log.assert_configure_log(
            args.log_path, args.pattern, args.label, args.error, marker=args.marker
        )
    if args.command == "capability-vector":
        # `_CAPABILITY_VECTOR_PLATFORMS` is PERMANENT, same shape as
        # `_CODEC_PROBE_PLATFORMS`: android has no capability-vector step
        # at all (capability.py docstring; android_build.yml:216 is an
        # honest SKIP echo, not a probe call) -- not "not yet migrated".
        if args.platform not in _CAPABILITY_VECTOR_PLATFORMS:
            print(
                f"::error::capability-vector has no --platform {args.platform!r} leg -- "
                "android has no capability-vector step, permanently "
                "(capability.py docstring: its S-E2 step is an honest SKIP echo)",
                file=sys.stderr,
            )
            return 2
        import ci.capability as capability

        return capability.capability_vector(
            args.platform,
            args.kind,
            source=args.source,
            dylib_path=args.dylib_path,
            expect=args.expect,
            expect_cap=args.expect_cap,
            json_out=args.json_out,
            workspace=args.workspace,
            log_path=args.log_path,
        )
    if args.command == "build-zlib":
        # `build-zlib` was declared in the frozen CLI-surface docstring and
        # its subparser since WI-1/push-1 but had NO dispatch branch until
        # now -- it silently fell through to the former not-implemented
        # placeholder (loud rc=2, but a static reader who only checks
        # "does a subparser/docstring entry
        # exist" would wrongly conclude this command was already wired).
        # Module owner: impl-15 (zlib_build.py, push 8, `windows_toolchain`
        # sibling) -- `build_zlib(version: str) -> int`, `--version`
        # spelling frozen, do not rename either side.
        import ci.zlib_build as zlib_build

        return zlib_build.build_zlib(args.version, args.workspace)
    if args.command == "verify-vulkan-lib":
        import ci.windows_toolchain as windows_toolchain

        return windows_toolchain.verify_vulkan_lib(args.vulkan_sdk)
    if args.command == "assert-vs-component":
        import ci.windows_toolchain as windows_toolchain

        return windows_toolchain.assert_vs_component(args.component)
    if args.command == "cross-stage1-windows":
        import ci.windows_toolchain as windows_toolchain

        return windows_toolchain.cross_stage1(args.build_dir, args.aot_target)
    if args.command == "vcpkg-baseline":
        import ci.provision as provision

        return provision.vcpkg_baseline("native/vcpkg/vcpkg.json", args.github_env)
    if args.command == "vcpkg-bootstrap":
        import ci.provision as provision

        return provision.vcpkg_bootstrap(args.baseline, args.runner_temp)
    if args.command == "vcpkg-install":
        import ci.provision as provision

        return provision.vcpkg_install(args.triplet, args.workspace, args.runner_temp, args.feature)
    if args.command == "assert-vcpkg-artefacts":
        # PERMANENT exclusion, same shape as _CODEC_PROBE_PLATFORMS. WIDENED
        # (push 8) to admit macOS now that provision.py has a real
        # `_assert_vcpkg_artefacts_macos` branch (81fc2b94) -- confirmed by
        # reading that commit's signature directly, not assumed. Any other
        # platform still gets a clean ::error:: + exit 2 instead of an
        # uncaught ValueError traceback (found by smoke-test, not by a unit
        # test: unit tests only exercised the module function directly,
        # never the CLI's own rejection path).
        _VCPKG_ARTEFACT_PLATFORMS = frozenset({"linux", "macos"})
        if args.platform not in _VCPKG_ARTEFACT_PLATFORMS:
            print(
                f"::error::assert-vcpkg-artefacts has no --platform {args.platform!r} leg -- "
                "only 'linux' and 'macos' are ported, see provision.py's module docstring)",
                file=sys.stderr,
            )
            return 2
        import ci.provision as provision

        return provision.assert_vcpkg_artefacts(
            args.platform, args.triplet, args.runner_temp, arch_tag=args.arch_tag
        )
    if args.command == "verify-interpreter":
        import ci.provision as provision

        return provision.verify_interpreter(args.forbid_hostedtoolcache)
    if args.command == "ensure-cmake":
        import ci.provision as provision

        return provision.ensure_cmake(args.min)
    if args.command == "dist-build":
        import ci.dist_build as dist_build

        return dist_build.dist_build(
            args.component, args.platform, args.arch, args.dist, args.rc_marker,
            android_ndk=args.android_ndk,
        )
    if args.command == "dist-list":
        import ci.dist_build as dist_build

        return dist_build.dist_list(args.dist)
    if args.command == "provision":
        if args.provision_command == "ninja":
            import ci.provision as provision

            return provision.ninja()
        if args.provision_command == "apt":
            import ci.provision as provision

            return provision.apt(args.packages)
        if args.provision_command == "locate-clang-cl":
            import ci.windows_toolchain as windows_toolchain

            return windows_toolchain.locate_clang_cl(args.github_path)
        if args.provision_command == "llvm":
            import ci.windows_toolchain as windows_toolchain

            return windows_toolchain.install_llvm(args.runner_temp, args.github_path)
        if args.provision_command == "git-safe-directory":
            import ci.provision as provision

            return provision.git_safe_directory(args.workspace)
        return 2
    if args.command == "vcpkg":
        import ci.vcpkg as vcpkg_mod

        if args.vcpkg_command == "baseline":
            return vcpkg_mod.baseline(args.manifest, args.github_env)
        if args.vcpkg_command == "bootstrap":
            return vcpkg_mod.bootstrap(args.root, args.baseline)
        if args.vcpkg_command == "install":
            return vcpkg_mod.install(
                args.manifest_root, args.install_root, args.triplet, args.feature, args.rc_marker
            )
        if args.vcpkg_command == "assert-aom-artifact":
            return vcpkg_mod.assert_aom_artifact(args.prefix)
        if args.vcpkg_command == "export-prefix":
            return vcpkg_mod.export_prefix(args.prefix, args.github_env)
        return 2
    if args.command in _PLATFORM_COMMANDS or args.command in _PLATFORMLESS_COMMANDS:
        return _no_handler_for_platform(args.command)
    return 2


def _selftest() -> int:
    import unittest

    tests_dir = Path(__file__).resolve().parent / "ci" / "tests"
    loader = unittest.TestLoader()
    suite = loader.discover(str(tests_dir), top_level_dir=str(Path(__file__).resolve().parent))
    result = unittest.TextTestRunner(verbosity=0).run(suite)
    print(
        f"CI-SELFTEST: tests={result.testsRun} "
        f"failures={len(result.failures)} errors={len(result.errors)}"
    )
    return 0 if result.wasSuccessful() else 1


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.command is None:
        parser.print_help()
        return 2
    if args.command in _PLATFORM_COMMANDS:
        _enforce_arch_requirement(parser, args)
        _enforce_orientation_flags(parser, args)
        _enforce_codec_probe_flags(parser, args)
        _enforce_capability_vector_flags(parser, args)
        _enforce_stage_flags(parser, args)
        _enforce_dt_needed_flags(parser, args)
        _enforce_import_closure_flags(parser, args)
        _enforce_assert_exports_flags(parser, args)
        _enforce_verify_artifact_flags(parser, args)
    return dispatch(args)


if __name__ == "__main__":
    sys.exit(main())
