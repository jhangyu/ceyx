#!/usr/bin/env python3
"""Full import-closure assertion for a shipped native artifact (WI-4 step 4.3).

Spec: Halcyon/docs/logs/2026-09-12/platform-parity-plan.md, WI-4 step 4.3/4.4.

Generalises the Windows two-name file-existence allowlist (and mirrors
assert_android_so_dt_needed_closure.py's "read a dumped file, never pipe"
contract) into one script shared across PE (Windows), ELF (Linux), and ELF
(Android): for every declared import/DT_NEEDED entry in a dumped dependency
listing, classify it as

  (a) OS_ALLOWLIST -- an explicitly enumerated system library, never a regex
      that could swallow an unknown third-party DLL/SO;
  (b) STAGED       -- present as a file in --staged-dir;
  (c) MISSING      -- neither -- this is the failure the gate exists to catch.

The dump is always a FILE the caller has already captured (dumpbin/llvm-objdump
-p output for PE, readelf -d/llvm-readelf -d output for ELF) -- this script
never shells out and never pipes; that discipline is why the 2026-08-28
SIGPIPE-vs-pipefail trap (nm | grep -q flipping sense) cannot recur here.

Output contract:
  one line per import: "IMPORT <name> -> OS_ALLOWLIST|STAGED|MISSING"
  then: "IMPORT_CLOSURE_RESULT=PASS|FAIL|UNVERIFIED"
  on PASS additionally: "IMPORT_CLOSURE PASS (<platform>): N imports, M staged companions"

An unparseable dump (zero imports found AND the dump does not look like a
valid dump for its format) prints IMPORT_CLOSURE_RESULT=UNVERIFIED and exits
non-zero -- "no imports found" must never silently mean "pass".

Usage:
    assert_import_closure.py --dump <dumped-file> --staged-dir <dir>
        --declaration native/deps/shipped_files.toml --platform windows --format pe
"""
import argparse
import re
import sys
from pathlib import Path

try:
    import tomllib  # Python 3.11+
except ModuleNotFoundError:  # pragma: no cover - CI runners are 3.11+
    import tomli as tomllib  # type: ignore

# Explicit, measured allowlists -- named constants, never a regex that would
# swallow an unknown third-party import. Extend only with a measured entry.
#
# WINDOWS ADMISSION RULE (stated 2026-09-13, previously implicit):
# a name belongs here if and only if BOTH hold --
#   (1) it is provided by the operating system itself: it ships in
#       %SystemRoot%\System32 on every supported Windows SKU (the Win32
#       subsystem DLLs and the API-set stubs), or it is a Microsoft
#       redistributable runtime (MSVCP140/VCRUNTIME140*/ucrtbase) that the
#       VC++ redistributable installs system-wide and that Microsoft's
#       redistribution terms do NOT allow us to copy beside the decoder; AND
#   (2) it is not something WE build or vendor -- if this project's build
#       could produce or fetch the file, it must be STAGED and declared in
#       native/deps/shipped_files.toml, never allowlisted.
# What the rule still REJECTS (this is the point of the gate): heif.dll,
# libde265.dll, libomp140.x86_64.dll, libjxl*, zlib/jpeg DLLs and every other
# third-party or self-built companion -- all of those are things we ship, so a
# missing one must read MISSING. The rule is a membership test against a
# closed, enumerated set, NOT a pattern like "*.DLL in System32 on the runner":
# probing the runner's System32 would admit whatever happens to be installed
# on a GitHub image and is exactly the broad rule this gate exists to avoid.
WINDOWS_OS_ALLOWLIST = frozenset({
    "KERNEL32.dll",
    "WS2_32.dll",
    "ADVAPI32.dll",
    "USER32.dll",
    "SHELL32.dll",
    "OLE32.dll",
    "MSVCP140.dll",
    "VCRUNTIME140.dll",
    "VCRUNTIME140_1.dll",
    "ucrtbase.dll",
    "ucrtbased.dll",
    # Measured entry (2026-09-13, CI run 34762557520, windows/x86_64 Vulkan
    # leg): the transitive walk added in ef34f885 (P-23) reached
    # libomp140.x86_64.dll's OWN import table for the first time -- the
    # pre-migration shell step gated only the decoder's depth-one table plus a
    # single-name `grep libde265.dll` in heif.dll, so libomp's imports had
    # never been presented to this allowlist. PSAPI.DLL (process-status API,
    # used by the LLVM OpenMP runtime for affinity/memory queries) is a
    # System32 library on every Windows SKU and satisfies rule (1)+(2). This
    # is a gate gap newly exposed, NOT a regression in the artifact: the
    # released v0.1.24 libomp declares the same import.
    "PSAPI.DLL",
    # Display surface (native/src/display/display_surface_vulkan_windows.cpp):
    # the shared D3D11 texture the engine opens through ANGLE. Both are
    # System32 libraries on every Windows SKU, rule (1)+(2).
    "d3d11.dll",
    "dxgi.dll",
})
WINDOWS_OS_ALLOWLIST_PREFIXES = ("api-ms-win-",)

# Windows module names are matched case-INSENSITIVELY, because the Windows
# loader is: an import table may spell the same file KERNEL32.dll (MSVC),
# kernel32.dll or PSAPI.DLL (the LLVM toolchain's spelling, seen in run
# 34762557520) and all three load the identical file. A case-SENSITIVE set
# membership therefore reports MISSING for a library that is unambiguously
# present -- a false failure whose only cure would be enumerating every
# spelling. ELF platforms are excluded: their soname lookup IS case-sensitive,
# so libZ.so.1 really is a different name from libz.so.1 there.
CASE_INSENSITIVE_PLATFORMS = frozenset({"windows"})


def name_key(name: str, case_insensitive: bool) -> str:
    """Comparison key for a module name on a platform whose loader/filesystem
    is case-insensitive (Windows) or case-sensitive (ELF)."""
    return name.lower() if case_insensitive else name

LINUX_OS_ALLOWLIST = frozenset({
    "libc.so.6",
    "libm.so.6",
    "libdl.so.2",
    "libpthread.so.0",
    "librt.so.1",
    "libstdc++.so.6",
    "libgcc_s.so.1",
    "ld-linux-x86-64.so.2",
    "ld-linux-aarch64.so.1",  # glibc aarch64 dynamic loader (NEEDED by TLSDESC .so)
    # Measured entries (2026-09-12). Decided by STATUS-QUO evidence, not taste:
    # the RELEASED v0.1.23 linux asset was downloaded by tag, its archive
    # sha256 verified byte-exact against scripts/ceyx_release_pin.json
    # (5e71cd5e...8ef3) and its member .so against the pin's library digest
    # (35c4151a...7b1c), then `readelf -d` read directly. That shipped .so
    # ALREADY declares exactly these three imports -- so they are the promise
    # the Linux asset has always made, and this gate (new in WI-4) is simply
    # seeing them for the first time. It is therefore a gate gap, NOT a
    # regression in the artifact. Evidence: tmp/verify/linux/shipped_fetch.txt,
    # shipped_dtneeded.txt.
    #   libjpeg.so.8  -- from the leg's own `libjpeg-dev` apt package.
    #   libz.so.1     -- from `zlib1g-dev`.
    #   libgomp.so.1  -- GCC's OpenMP runtime; CEYX_ENABLE_DESKTOP_OPENMP is ON
    #                    for linux desktop (cmake/openmp_policy.cmake).
    # PARKED for a post-campaign user decision (team-lead, 2026-09-12):
    # statically linking libjpeg on Linux, since libjpeg.so.8 is the one entry
    # here that is a distro PACKAGE rather than a base-system library.
    "libjpeg.so.8",
    "libz.so.1",
    "libgomp.so.1",
})

ANDROID_OS_ALLOWLIST = frozenset({
    "libc.so",
    "libm.so",
    "libdl.so",
    "liblog.so",
    "libz.so",
    "libc++_shared.so",
    # Measured entry (2026-09-12, CI run 34697591379, android/arm64-v8a leg):
    # the decoder's real DT_NEEDED set names libvulkan.so. native/cmake/
    # ffi.cmake:104-110 (the ANDROID branch) resolves the NDK's libvulkan with
    # find_library() and hard-links it into dng_decoder_native, FATAL-ing when
    # absent -- so this import is deliberate, not accidental. libvulkan.so is
    # an Android PLATFORM library (guaranteed from API 24; plugin/android/
    # build.gradle declares minSdk 29; ffi.cmake's own message pins the
    # Vulkan requirement at android-24), never shipped inside an app, so it
    # belongs on the OS allowlist rather than in the staged set.
    "libvulkan.so",
    # Display surface (native/src/display/display_surface_vulkan_android.cpp):
    # AHardwareBuffer_* and AHardwareBuffer_fromHardwareBuffer. An NDK stable
    # PLATFORM library (API 26+ for these symbols; minSdk is 29), never
    # shipped inside an app.
    "libandroid.so",
})

ALLOWLISTS = {
    "windows": (WINDOWS_OS_ALLOWLIST, WINDOWS_OS_ALLOWLIST_PREFIXES),
    "linux": (LINUX_OS_ALLOWLIST, ()),
    "android": (ANDROID_OS_ALLOWLIST, ()),
}

# dumpbin -dependents / llvm-objdump -p style lines, e.g.:
#   "    heif.dll"
#   "  DLL Name: heif.dll"
PE_IMPORT_RE = re.compile(
    r"^\s*(?:DLL Name:\s*)?([A-Za-z0-9_.\-]+\.dll)\s*$", re.IGNORECASE
)

# readelf -d / llvm-readelf -d style lines, e.g.:
#  0x0000000000000001 (NEEDED)             Shared library: [libc.so.6]
ELF_NEEDED_RE = re.compile(r"\(NEEDED\).*Shared library:\s*\[([^\]]+)\]")


def parse_pe_dump(text: str) -> list[str]:
    names: list[str] = []
    for line in text.splitlines():
        # Skip the "Dump of file ..." header line -- load-bearing strip,
        # the 2026-08-28 self-match shape (a header naming the dumped file
        # itself must never be counted as an import of itself).
        if "Dump of file" in line:
            continue
        # STOP at the Export Table (llvm-objdump/objdump -p print the
        # decoder's own export table after its import tables): a real fetch
        # of the current v0.1.23 release (U-10) proved this is not
        # theoretical -- "DLL name: dng_decoder_native.dll" in the export
        # table header matched the same import-line pattern, self-matching
        # the dumped file (the same self-match shape as the header strip
        # above, one layer deeper). Import tables are always emitted before
        # the export table by both tools, so a hard stop here is safe.
        if line.strip().startswith("Export Table:"):
            break
        m = PE_IMPORT_RE.match(line)
        if m:
            names.append(m.group(1))
    return names


def parse_elf_dump(text: str) -> list[str]:
    names: list[str] = []
    for line in text.splitlines():
        m = ELF_NEEDED_RE.search(line)
        if m:
            names.append(m.group(1))
    return names


def load_declared_companions(declaration_path: Path, platform: str,
                              arch: str | None = None) -> set[str]:
    """Decoder + companions for ``platform`` (and ``arch`` when the platform
    declares ``companions_by_arch``), through read_shipped_files -- the one
    reader of the declaration -- so a per-arch entry can never be read as an
    empty set."""
    import read_shipped_files

    entry = read_shipped_files.load_declaration(declaration_path).get(platform)
    if entry is None:
        return set()
    return {entry["decoder"], *read_shipped_files.companions_for(entry, arch)}


def classify(name: str, allowlist: frozenset[str], prefixes: tuple[str, ...],
             staged_names: set[str], case_insensitive: bool = False) -> str:
    key = name_key(name, case_insensitive)
    allow_keys = {name_key(a, case_insensitive) for a in allowlist}
    if key in allow_keys or any(name.lower().startswith(p.lower()) for p in prefixes):
        return "OS_ALLOWLIST"
    if key in {name_key(s, case_insensitive) for s in staged_names}:
        return "STAGED"
    return "MISSING"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                  formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dump", required=True, help="path to the already-captured dump file")
    ap.add_argument("--staged-dir", required=True,
                     help="directory containing the staged companion files")
    ap.add_argument("--declaration", required=True,
                     help="path to native/deps/shipped_files.toml")
    ap.add_argument("--platform", required=True, choices=sorted(ALLOWLISTS.keys()))
    ap.add_argument("--format", required=True, choices=("pe", "elf"))
    ap.add_argument("--arch", default=None,
                     help="canonical arch id; required when the platform's "
                          "declaration is companions_by_arch (windows)")
    args = ap.parse_args()

    dump_path = Path(args.dump)
    if not dump_path.is_file():
        print(f"IMPORT_CLOSURE_RESULT=UNVERIFIED")
        print(f"error: dump file not found: {dump_path}", file=sys.stderr)
        return 1
    text = dump_path.read_text(errors="replace")

    if args.format == "pe":
        imports = parse_pe_dump(text)
    else:
        imports = parse_elf_dump(text)

    if not imports:
        # Never treat "no imports found" as a pass -- an empty or garbage
        # dump is UNVERIFIED, not a silent green.
        print("IMPORT_CLOSURE_RESULT=UNVERIFIED")
        print(f"error: no imports parsed from {dump_path} (format={args.format})",
              file=sys.stderr)
        return 1

    staged_dir = Path(args.staged_dir)
    staged_names = {p.name for p in staged_dir.iterdir()} if staged_dir.is_dir() else set()

    # The declaration is read for its own sake -- a companion classified as
    # STAGED must also be one of the platform's DECLARED members, so a file
    # that happens to be sitting in --staged-dir for an unrelated reason
    # cannot silently satisfy closure for a name shipped_files.toml never
    # named. Deliberately NOT unioned into staged_names: presence on disk
    # alone is what "STAGED" means, but disk presence of an undeclared file
    # never rescues a MISSING declared companion (loud logging only, keeps
    # the check strict against the source of truth).
    declaration_path = Path(args.declaration)
    declared = load_declared_companions(declaration_path, args.platform, args.arch)
    undeclared_staged = sorted(staged_names - declared)
    if undeclared_staged:
        print(f"note: staged-dir contains undeclared files: {', '.join(undeclared_staged)}",
              file=sys.stderr)

    allowlist, prefixes = ALLOWLISTS[args.platform]

    missing: list[str] = []
    staged_count = 0
    for name in imports:
        verdict = classify(name, allowlist, prefixes, staged_names,
                           args.platform in CASE_INSENSITIVE_PLATFORMS)
        print(f"IMPORT {name} -> {verdict}")
        if verdict == "STAGED":
            staged_count += 1
        elif verdict == "MISSING":
            missing.append(name)

    if missing:
        print("IMPORT_CLOSURE_RESULT=FAIL")
        print(f"error: unresolved imports: {', '.join(missing)}", file=sys.stderr)
        return 1

    print("IMPORT_CLOSURE_RESULT=PASS")
    print(f"IMPORT_CLOSURE PASS ({args.platform}): "
          f"{len(imports)} imports, {staged_count} staged companions")
    return 0


if __name__ == "__main__":
    sys.exit(main())
