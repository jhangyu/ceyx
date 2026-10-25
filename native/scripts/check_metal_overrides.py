"""Standing guard: fail the build if a ceyx strong override of a weak Halide
Metal runtime symbol is not the definition the shipped image links.

WHY: ceyx replaces weak Halide v21 Metal runtime functions with strong
definitions compiled into the dylib (dng_metal_context.cpp, dng_copy_lock.cpp,
metal_command_buffer_status.cpp, raw_gpu_timing_probe.cpp). Two silent ways to
lose one:
  * a Halide bump renames or drops the weak function, so the ceyx definition
    still links but nothing calls it any more;
  * the ceyx definition stops being compiled in (guard, file list), so the weak
    upstream body wins.
Either one drops behaviour with no error: e.g. without the command-buffer
overrides a failed Metal kernel returns success to its decode again.

WHAT IT CHECKS (nm -m, captured then matched, never a pipeline):
  1. the generated Halide runtime object still DEFINES every symbol as a weak
     external (the function ceyx replaces still exists under that name);
  2. the image defines every symbol as a NON-weak external (the ceyx body won).
Positive control on every run: _halide_device_malloc must read as weak in the
runtime object AND in the image (ceyx does not override it), so a classifier
that has rotted into constant answers cannot report green.

Exit: 0 all overrides linked; 1 an override is missing or lost; 2 instrument
unusable (no file, nm failed, control did not fire). Never 0 on no data.

Usage: check_metal_overrides.py <halide_runtime.o> <mach-o image>
"""
import subprocess
import sys

OVERRIDES = (
    "_halide_metal_acquire_context",
    "_halide_metal_release_context",
    "_halide_metal_command_buffer_completion_handler",
    "_halide_copy_to_host",
    "_halide_copy_to_device",
    "_halide_buffer_copy",
    "_halide_device_sync",
    "__ZN6Halide7Runtime8Internal5Metal20wait_until_completedEP27halide_metal_command_buffer",
    "__ZN6Halide7Runtime8Internal5Metal36add_command_buffer_completed_handlerEP27halide_metal_command_bufferPNS2_46command_buffer_completed_handler_block_literalE",
    "__ZN6Halide7Runtime8Internal5Metal23new_library_with_sourceEP19halide_metal_devicePKcm",
)
CONTROL = "_halide_device_malloc"


def definitions(path):
    """{symbol: 'weak' | 'strong'} for every defined external symbol of `path`."""
    proc = subprocess.run(["nm", "-m", path], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        print(f"metal-overrides: INSTRUMENT nm -m {path} rc={proc.returncode}: "
              f"{proc.stderr.decode('utf-8', 'replace').strip()}")
        sys.exit(2)
    result = {}
    for line in proc.stdout.decode("utf-8", "replace").splitlines():
        if "(undefined)" in line or " external " not in line:
            continue
        name = line.split()[-1]
        result[name] = "weak" if " weak external " in line else "strong"
    return result


def main(argv):
    if len(argv) != 3:
        print(__doc__.strip().splitlines()[-1])
        return 2
    runtime, image = definitions(argv[1]), definitions(argv[2])
    if runtime.get(CONTROL) != "weak" or image.get(CONTROL) != "weak":
        print(f"metal-overrides: INSTRUMENT control {CONTROL} expected weak in both, "
              f"got runtime={runtime.get(CONTROL)} image={image.get(CONTROL)}")
        return 2
    failed = 0
    for sym in OVERRIDES:
        upstream, linked = runtime.get(sym), image.get(sym)
        if upstream != "weak":
            print(f"metal-overrides: FAIL {sym}: Halide runtime object has {upstream or 'no definition'}, "
                  f"expected weak (renamed or dropped upstream: the ceyx override is dead)")
            failed += 1
        if linked != "strong":
            print(f"metal-overrides: FAIL {sym}: image has {linked or 'no definition'}, "
                  f"expected the ceyx strong definition")
            failed += 1
    if failed:
        return 1
    print(f"metal-overrides: OK {len(OVERRIDES)} overrides linked strong over weak upstream "
          f"(control {CONTROL} weak)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
