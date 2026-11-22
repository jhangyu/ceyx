#!/usr/bin/env python3
"""Exit-code gates driven through the production C ABI of the decoder library.

Subcommands (each exits 0 = pass, 1 = fail, 77 = declared skip with reason):

The forced-discrete child runs only where DISCRETE_MODE_PLATFORMS says a
discrete GPU can exist (Windows, Linux). On macOS and Android every gate runs
the natural child only, and bit-exact, which compares the two children,
declares a skip (in `all` it is left out).

  bit-exact     Decodes the sample corpus in two child processes - natural and
                with CEYX_GPU_MEMORY_MODEL=discrete - and fails if any output
                byte differs.
                Pre-registered judging rules:
                  1. the forced child must print a stderr line containing
                     "ev=capability", "override=discrete" and
                     "unified_memory=0" (the capability record's effective
                     memory model), otherwise the
                     gate fails with "override not honoured" (the variable is
                     ignored by a build that does not implement it);
                  2. every file must decode (rc 0) in both children;
                  3. the SHA-256 of every output must be equal.
  idle-memory   Two child processes, natural and CEYX_GPU_MEMORY_MODEL=discrete,
                each judged alone: allocated-size floor before the first decode,
                decode burst, ceyx_native_idle_shrink(0), allocated size again.
                Pass iff after - floor <= --tolerance-mib (default 16) in both;
                the forced child fails when its capability record reports
                unified_memory=1 (override not honoured).
                Allocated size = ceyx_debug_gpu_device_allocated_bytes (Metal
                MTLDevice.currentAllocatedSize; Vulkan VK_EXT_memory_budget
                heapUsage summed over device-local heaps), the same call on every
                host. A host whose adapter answers -1 declares a skip.
  transfer-bytes
                Two child processes, natural and CEYX_GPU_MEMORY_MODEL=discrete.
                Each decodes every file once to warm the arena and parameter
                cache (not counted), resets the counters, decodes once more and
                reads ceyx_debug_gpu_transfer_counters.
                Pre-registered expected bytes of that one decode, with
                px = width * height of the output (PLAN.md "Copies per 24MP
                decode": 48.7 MB up = 2 B/px mosaic, 97.3 MB down = 4 B/px RGBA).
                The row (arm) is the capability record's effective memory model
                printed by that child (unified_memory=1 -> unified, 0 -> discrete),
                so a real discrete GPU is judged by its discrete row.
                  arm        host_to_device  down (D2H + D2D)  cpu_copy
                  unified    0               0                 2 * px
                  discrete   2 * px          4 * px            2 * px
                Each route is also decoded the same way in yuv420 (planes
                written in place in the slot); its rows are the same except
                discrete down = the yuv420 byte count
                (ceyx_output_format_byte_count), one device copy of the frame.
                Every row has a non-zero value (cpu_copy), so counters that never
                increment fail. Verdict per cell: expected 0 -> observed must be 0;
                expected > 0 -> |observed - expected| <= 5% of expected (crop
                margins and row padding). Routes: dng =
                image_samples/lossless_dng_sample.dng, raw =
                image_samples/raw_sample.arw, dng_opcode_lists =
                native/tests/data/opcode_list1_scale_per_row_bayer16.dng and
                native/tests/data/opcode_list2_map_polynomial_gain_map_bayer16.dng
                (16-bit bayer DNGs whose OpcodeList1 ScalePerRow, and OpcodeList2
                MapPolynomial then GainMap, run on the GPU: zero extra
                device-to-host copies; each file is judged by the rows above). The lossy DNG route is not gated
                (its mosaic is not 2 B/px). "down" sums D2H and D2D because the
                device-to-host-slot copy is counted as either kind depending on
                how the slot is bound. No threshold is tuned after seeing numbers.

  all           The three gates above from two child processes, natural and
                forced-discrete. Each child: allocated-size floor, the
                --repeats decode burst over the corpus (hashes from its first
                pass), the transfer-bytes decodes, allocated size after
                decoding, ceyx_native_idle_shrink(0), allocated size again.
                bit-exact compares the two children, transfer-bytes judges
                each, idle-memory judges each. Every rule above
                is unchanged; exit 1 if any gate fails, else 77 if any gate
                declared a skip, else 0.

The children are this same script with --worker, so the library is loaded in
the process whose allocations are measured. Each child times its own checks
(check_time.py `[CHECK TIME] GpuGates worker <mode> <check>` lines, forwarded by
the parent): "library load", "gpu init" (GPU device creation + floor read), one
"decode <file>" per decode (the burst repeats each), one
"transfer <file> rgba8|yuv420" per counted transfer, and "idle shrink"; the
parent adds "process overhead" = the child's wall time minus those units. The
forced-discrete child's names end in " forced-discrete". The phone driver
(gpu_gate_device_driver.cpp) prints the same names.
"""
import argparse
import ctypes
import hashlib
import json
import os
import platform
import subprocess
import sys
import time

from check_time import emit, timed

SKIP_RC = 77
ENV_NAME = "CEYX_GPU_MEMORY_MODEL"
# User ruling R14 2026-10-24 (TEST_SUITE_90S_CONTRACT.md): only Windows and
# Linux hosts can have a discrete GPU, so only they run the forced-discrete
# mode; macOS and Android run the natural (default) mode only.
DISCRETE_MODE_PLATFORMS = frozenset({"Windows", "Linux"})
TOLERANCE_MIB_DEFAULT = 16
REPEATS_DEFAULT = 3
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
CORPUS_DEFAULT = [
    "image_samples/lossless_dng_sample.dng",
    "image_samples/lossy_dng_sample.dng",
    "image_samples/bayer_conc_a.dng",
    "image_samples/raw_sample.arw",
]
TRANSFER_ROUTES = {"dng": ("image_samples/lossless_dng_sample.dng",), "raw": ("image_samples/raw_sample.arw",),
                   "dng_opcode_lists": ("native/tests/data/opcode_list1_scale_per_row_bayer16.dng",
                                        "native/tests/data/opcode_list2_map_polynomial_gain_map_bayer16.dng")}
TRANSFER_FILES = [relative for files in TRANSFER_ROUTES.values() for relative in files]
TRANSFER_TOLERANCE = 0.05
KIND_HOST_TO_DEVICE, KIND_DEVICE_TO_HOST, KIND_DEVICE_TO_DEVICE, KIND_CPU_COPY = range(4)
YUV420 = 1  # kCeyxOutputFormatYuv420


class DngResult(ctypes.Structure):  # byte-exact with dng_ffi_api.h
    _fields_ = [("rgba_data", ctypes.c_void_p), ("width", ctypes.c_int32),
                ("height", ctypes.c_int32), ("error_code", ctypes.c_int32),
                ("decode_ms", ctypes.c_double), ("process_ms", ctypes.c_double)]


def library_path(build_dir):
    suffix = {"Darwin": "dylib", "Windows": "dll"}.get(platform.system(), "so")
    prefix = "" if platform.system() == "Windows" else "lib"
    return os.path.join(ROOT, build_dir, f"{prefix}dng_decoder_native.{suffix}")


def load_library(path):
    lib = ctypes.CDLL(path)
    lib.ceyx_probe_output_size.argtypes = [ctypes.c_char_p, ctypes.c_int32,
                                           ctypes.POINTER(ctypes.c_int32), ctypes.POINTER(ctypes.c_int32)]
    lib.ceyx_probe_output_size.restype = ctypes.c_int32
    lib.ceyx_decode_into_buffer.argtypes = [ctypes.c_char_p, ctypes.c_int32, ctypes.c_void_p, ctypes.c_size_t]
    lib.ceyx_decode_into_buffer.restype = ctypes.POINTER(DngResult)
    lib.ceyx_probe_output_size_format.argtypes = [ctypes.c_char_p, ctypes.c_int32, ctypes.c_int32,
                                                  ctypes.POINTER(ctypes.c_int32), ctypes.POINTER(ctypes.c_int32),
                                                  ctypes.POINTER(ctypes.c_int64)]
    lib.ceyx_probe_output_size_format.restype = ctypes.c_int32
    lib.ceyx_decode_into_buffer_format.argtypes = [ctypes.c_char_p, ctypes.c_int32, ctypes.c_void_p,
                                                   ctypes.c_size_t, ctypes.c_int32, ctypes.c_void_p]
    lib.ceyx_decode_into_buffer_format.restype = ctypes.POINTER(DngResult)
    lib.dng_free_result.argtypes = [ctypes.POINTER(DngResult)]
    lib.ceyx_native_idle_shrink.argtypes = [ctypes.c_int32]
    lib.ceyx_native_idle_shrink.restype = ctypes.c_int64
    lib.ceyx_native_release_gpu.argtypes = []
    lib.ceyx_native_release_gpu.restype = None
    lib.ceyx_pool_aligned_alloc.argtypes = [ctypes.c_size_t]
    lib.ceyx_pool_aligned_alloc.restype = ctypes.c_void_p
    lib.ceyx_pool_aligned_free.argtypes = [ctypes.c_void_p]
    lib.ceyx_pool_aligned_free.restype = None
    lib.ceyx_debug_gpu_device_allocated_bytes.argtypes = [ctypes.POINTER(ctypes.c_uint64)]
    lib.ceyx_debug_gpu_device_allocated_bytes.restype = ctypes.c_int32
    lib.ceyx_debug_gpu_transfer_counters.argtypes = [ctypes.c_uint64 * 4, ctypes.c_uint64 * 4]
    lib.ceyx_debug_gpu_transfer_counters.restype = ctypes.c_int32
    lib.ceyx_debug_gpu_transfer_counters_reset.argtypes = []
    lib.ceyx_debug_gpu_transfer_counters_reset.restype = None
    return lib


def probe_rgba8(lib, path):
    """(rc, width, height) of the rgba8 output; a non-positive size reads as rc -1."""
    width, height = ctypes.c_int32(), ctypes.c_int32()
    rc = lib.ceyx_probe_output_size(path.encode(), 0, ctypes.byref(width), ctypes.byref(height))
    if rc != 0 or width.value <= 0 or height.value <= 0:
        return rc or -1, 0, 0
    return 0, width.value, height.value


def decode_rgba8(lib, path, slot, size):
    """rgba8 decode into the pool slot `slot` of `size` bytes. Returns the decode rc."""
    result = lib.ceyx_decode_into_buffer(path.encode(), 0, slot, size)
    rc = result.contents.error_code if result else -1
    lib.dng_free_result(result)
    return rc


def decode_file(lib, path, with_digest):
    """Decodes into a pool slot (the production destination).
    Returns (rc, sha256 hex of the slot when with_digest and rc 0 else None, width, height).
    Hashing a 24MP frame costs more than decoding it, so only callers whose
    digest is compared ask for one."""
    rc, width, height = probe_rgba8(lib, path)
    if rc != 0:
        return rc, None, 0, 0
    size = width * height * 4
    slot = lib.ceyx_pool_aligned_alloc(size)
    if not slot:
        return -1, None, width, height
    try:
        rc = decode_rgba8(lib, path, slot, size)
        digest = (hashlib.sha256((ctypes.c_char * size).from_address(slot)).hexdigest()
                  if with_digest and rc == 0 else None)
    finally:
        lib.ceyx_pool_aligned_free(slot)
    return rc, digest, width, height


def probe_yuv420(lib, path):
    """(rc, px, yuv420 byte count); a non-positive byte count reads as rc -1."""
    width, height, byte_count = ctypes.c_int32(), ctypes.c_int32(), ctypes.c_int64()
    rc = lib.ceyx_probe_output_size_format(path.encode(), 0, YUV420, ctypes.byref(width), ctypes.byref(height),
                                           ctypes.byref(byte_count))
    if rc != 0 or byte_count.value <= 0:
        return rc or -1, 0, 0
    return 0, width.value * height.value, byte_count.value


def decode_yuv420(lib, path, slot, size):
    """yuv420 decode into the pool slot `slot` of `size` bytes. Returns the decode rc."""
    result = lib.ceyx_decode_into_buffer_format(path.encode(), 0, slot, size, YUV420, None)
    rc = result.contents.error_code if result else -1
    lib.dng_free_result(result)
    return rc


def counted_transfer(lib, size, decode):
    """One pool slot of `size` bytes for both decodes of a check: a warm-up decode
    (not counted), counter reset, the counted decode. decode(slot) returns the rc.
    Returns (counted rc, byte counters); rc -1 when the slot cannot be allocated."""
    slot = lib.ceyx_pool_aligned_alloc(size)
    if not slot:
        return -1, [0, 0, 0, 0]
    try:
        decode(slot)
        lib.ceyx_debug_gpu_transfer_counters_reset()
        rc = decode(slot)
        bytes_out, counts_out = (ctypes.c_uint64 * 4)(), (ctypes.c_uint64 * 4)()
        lib.ceyx_debug_gpu_transfer_counters(bytes_out, counts_out)
    finally:
        lib.ceyx_pool_aligned_free(slot)
    return rc, list(bytes_out)


def device_allocated_bytes(lib):
    """Process bytes allocated on the GPU device, or None when the host cannot answer."""
    value = ctypes.c_uint64()
    return value.value if lib.ceyx_debug_gpu_device_allocated_bytes(ctypes.byref(value)) == 0 else None


def unit_name(mode, check):
    """[CHECK TIME] name of one unit of a child (the phone driver prints the same names); the
    forced-discrete child appends its label."""
    label = " forced-discrete" if os.environ.get(ENV_NAME) == "discrete" else ""
    return f"worker {mode} {check}{label}"


def transfer_decodes(lib, files, mode):
    """Per file, rgba8 then yuv420: one probe and one pool slot, a warm-up decode (not counted),
    counter reset, the counted decode."""
    out = {}
    for f in files:
        name = os.path.basename(f)
        with timed("GpuGates", unit_name(mode, f"transfer {name} rgba8")):
            rc, width, height = probe_rgba8(lib, f)
            counters = [0, 0, 0, 0]
            if rc == 0:
                size = width * height * 4
                rc, counters = counted_transfer(lib, size, lambda slot: decode_rgba8(lib, f, slot, size))
        with timed("GpuGates", unit_name(mode, f"transfer {name} yuv420")):
            yuv_rc, yuv_px, yuv_bytes = probe_yuv420(lib, f)
            yuv_counters = [0, 0, 0, 0]
            if yuv_rc == 0:
                yuv_rc, yuv_counters = counted_transfer(lib, yuv_bytes,
                                                        lambda slot: decode_yuv420(lib, f, slot, yuv_bytes))
        out[f] = {"rc": rc, "px": width * height, "bytes": counters,
                  "yuv420": {"rc": yuv_rc, "px": yuv_px, "yuv_bytes": yuv_bytes, "bytes": yuv_counters}}
    return out


def worker(args):
    mode = args.mode
    with timed("GpuGates", unit_name(mode, "library load")):
        lib = load_library(library_path(args.build_dir))
    with timed("GpuGates", unit_name(mode, "gpu init")):
        floor = device_allocated_bytes(lib)  # creates the GPU device
    files = [os.path.join(ROOT, f) for f in args.corpus]
    out = {"files": {}}
    if mode == "hash":
        for f in files:
            with timed("GpuGates", unit_name(mode, f"decode {os.path.basename(f)}")):
                rc, digest, _w, _h = decode_file(lib, f, True)
            out["files"][f] = {"rc": rc, "sha256": digest}
    elif mode == "transfer":
        out["files"] = transfer_decodes(lib, files, mode)
    else:  # memory, or all = memory with the hashes and the transfer decodes folded in
        if floor is None:
            out["unavailable"] = f"ceyx_debug_gpu_device_allocated_bytes answered -1 on {platform.system()}"
        out["floor_bytes"] = floor
        # bit-exact reads the first-pass digests, and only where it compares two children.
        compared = mode == "all" and len(forced_modes(args.system)) > 1
        for repeat in range(args.repeats):
            for f in files:
                with timed("GpuGates", unit_name(mode, f"decode {os.path.basename(f)}")):
                    rc, digest, _w, _h = decode_file(lib, f, compared and repeat == 0)
                entry = out["files"].setdefault(f, {"rc": rc, "sha256": digest})
                entry["rc"] = entry["rc"] or rc
        if mode == "all":
            out["transfer"] = transfer_decodes(lib, [os.path.join(ROOT, f) for f in TRANSFER_FILES], mode)
        out["after_decode_bytes"] = device_allocated_bytes(lib)
        with timed("GpuGates", unit_name(mode, "idle shrink")):
            out["shrink_released_bytes"] = lib.ceyx_native_idle_shrink(0)
            out["after_idle_bytes"] = device_allocated_bytes(lib)
    print("WORKER_JSON=" + json.dumps(out), flush=True)
    lib.ceyx_native_release_gpu()
    return 0


def run_child(args, mode, forced):
    env = dict(os.environ)
    env.pop(ENV_NAME, None)
    if forced:
        env[ENV_NAME] = "discrete"
    cmd = [sys.executable, os.path.abspath(__file__), "--worker", "--mode", mode,
           "--repeats", str(args.repeats), "--build-dir", args.build_dir, "--corpus", *args.corpus]
    started = time.monotonic()
    proc = subprocess.run(cmd, capture_output=True, text=True, env=env,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    whole = time.monotonic() - started
    payload, units = None, 0.0
    for line in proc.stdout.splitlines():
        if line.startswith("WORKER_JSON="):
            payload = json.loads(line[len("WORKER_JSON="):])
        elif line.startswith("[CHECK TIME] "):  # the child times each of its checks
            print(line, flush=True)
            units += float(line.rsplit("seconds=", 1)[1])
    label = " forced-discrete" if forced else ""
    emit("GpuGates", f"worker {mode} process overhead{label}", whole - units)
    return proc.returncode, payload, proc.stderr


def judge_bit_exact(natural_run, forced_run):
    """Each run = (rc, payload, stderr) of a child whose payload["files"] holds rc + sha256 per file."""
    (rc_n, natural, _err_n), (rc_f, forced, err_f) = natural_run, forced_run
    if rc_n != 0 or natural is None or rc_f != 0 or forced is None:
        print(f"GATE bit-exact FAIL: worker crashed (natural rc={rc_n} forced rc={rc_f})\n{err_f[-2000:]}")
        return 1
    honoured = any("ev=capability" in l and "|override=discrete" in l and "|unified_memory=0|" in l
                   for l in err_f.splitlines())
    if not honoured:
        print(f"GATE bit-exact FAIL: override not honoured - {ENV_NAME}=discrete run printed no "
              f"'ev=capability ... unified_memory=0 ... override=discrete' line, so both runs took the same path")
        return 1
    bad = 0
    for f, a in natural["files"].items():
        b = forced["files"][f]
        if a["rc"] != 0 or b["rc"] != 0:
            print(f"GATE bit-exact FAIL: {f} decode rc natural={a['rc']} forced={b['rc']}")
            bad += 1
        elif a["sha256"] is None or b["sha256"] is None:
            print(f"GATE bit-exact FAIL: {f} a child returned no digest natural={a['sha256']} forced={b['sha256']}")
            bad += 1
        elif a["sha256"] != b["sha256"]:
            print(f"GATE bit-exact FAIL: {f} output differs natural={a['sha256'][:16]} forced={b['sha256'][:16]}")
            bad += 1
        else:
            print(f"bit-exact {f} identical {a['sha256'][:16]}")
    print(f"GATE bit-exact {'FAIL' if bad else 'PASS'} files={len(natural['files'])} differing={bad}")
    return 1 if bad else 0


def judge_idle_memory(run, tolerance_mib, forced):
    label = "forced-discrete" if forced else "natural"
    rc, payload, err = run
    if rc != 0 or payload is None:
        print(f"GATE idle-memory FAIL: {label} worker crashed rc={rc}\n{err[-2000:]}")
        return 1
    if forced and capability_unified(err) is not False:
        print(f"GATE idle-memory FAIL: override not honoured - {ENV_NAME}=discrete child printed no "
              "capability line with unified_memory=0")
        return 1
    if "unavailable" in payload:
        print(f"GATE idle-memory SKIP: {label} {payload['unavailable']}")
        return SKIP_RC
    if any(v["rc"] != 0 for v in payload["files"].values()):
        print(f"GATE idle-memory FAIL: {label} a decode failed {payload['files']}")
        return 1
    mib = 1 << 20
    floor, peak, after = payload["floor_bytes"], payload["after_decode_bytes"], payload["after_idle_bytes"]
    if peak is None or after is None:
        print(f"GATE idle-memory FAIL: {label} the allocated-size query stopped answering after the first decode")
        return 1
    print(f"idle-memory {label} floor={floor / mib:.1f}MiB after_decode={peak / mib:.1f}MiB "
          f"after_idle={after / mib:.1f}MiB shrink_released={payload['shrink_released_bytes'] / mib:.1f}MiB")
    if peak <= floor:
        print(f"GATE idle-memory FAIL: {label} allocated size did not rise during decodes - "
              "instrument cannot see the allocation")
        return 1
    over = (after - floor) / mib
    ok = over <= tolerance_mib
    print(f"GATE idle-memory {'PASS' if ok else 'FAIL'} {label}: residual {over:.1f}MiB, tolerance {tolerance_mib}MiB")
    return 0 if ok else 1


def idle_verdict(rcs):
    return 1 if any(rc not in (0, SKIP_RC) for rc in rcs) else (SKIP_RC if SKIP_RC in rcs else 0)


def expected_transfer(unified, px, frame_bytes):
    """(host_to_device, down, cpu_copy) bytes - the pre-registered table in the header;
    frame_bytes = the output frame (4 * px rgba8, the yuv420 byte count)."""
    return (0, 0, 2 * px) if unified else (2 * px, frame_bytes, 2 * px)


def capability_unified(stderr_text):
    """unified_memory of the effective capability record, or None when no record line was printed."""
    for line in stderr_text.splitlines():
        if "ev=capability" in line:
            for field in line.split("|"):
                if field.startswith("unified_memory="):
                    return field.split("=", 1)[1] == "1"
    return None


def judge_transfer(run, forced, counted):
    """Mismatch count of one child; counted(payload) = its per-file transfer entries."""
    label = "forced-discrete" if forced else "natural"
    rc, payload, err = run
    if rc != 0 or payload is None:
        print(f"GATE transfer-bytes FAIL: {label} worker crashed rc={rc}\n{err[-2000:]}")
        return 1
    unified = capability_unified(err)
    if unified is None:
        print(f"GATE transfer-bytes FAIL: {label} child printed no 'ev=capability' line, the arm is unknown")
        return 1
    if forced and unified:
        print(f"GATE transfer-bytes FAIL: override not honoured - {ENV_NAME}=discrete child reports unified_memory=1")
        return 1
    arm = "unified" if unified else "discrete"
    bad = 0
    for route, relative in ((route, relative) for route, files in TRANSFER_ROUTES.items() for relative in files):
        rgba_entry = counted(payload)[os.path.join(ROOT, relative)]
        yuv_entry = rgba_entry.get("yuv420") or {"rc": "missing"}
        for output, entry, frame_bytes in (("rgba8", rgba_entry, 4 * rgba_entry["px"]),
                                           ("yuv420", yuv_entry, yuv_entry.get("yuv_bytes", 0))):
            if entry["rc"] != 0:
                print(f"GATE transfer-bytes FAIL: {label} {route} {os.path.basename(relative)} {output} decode rc={entry['rc']}")
                bad += 1
                continue
            counters = entry["bytes"]
            observed = (counters[KIND_HOST_TO_DEVICE],
                        counters[KIND_DEVICE_TO_HOST] + counters[KIND_DEVICE_TO_DEVICE], counters[KIND_CPU_COPY])
            expected = expected_transfer(unified, entry["px"], frame_bytes)
            for name, want, got in zip(("host_to_device", "down", "cpu_copy"), expected, observed):
                ok = got == 0 if want == 0 else abs(got - want) <= TRANSFER_TOLERANCE * want
                print(f"transfer-bytes {label} arm={arm} route={route} file={os.path.basename(relative)} output={output} {name} expected={want} "
                      f"observed={got} {'ok' if ok else 'MISMATCH'}")
                bad += 0 if ok else 1
    return bad


def transfer_verdict(bad):
    print(f"GATE transfer-bytes {'FAIL' if bad else 'PASS'} mismatches={bad}")
    return 1 if bad else 0


def forced_modes(system):
    """The `forced` flag of every child a gate runs on `system` (a platform.system() name, or "Android")."""
    return (False, True) if system in DISCRETE_MODE_PLATFORMS else (False,)


def gate_bit_exact(args):
    if len(forced_modes(args.system)) == 1:
        print(f"GATE bit-exact SKIP: no forced-discrete mode on {args.system} (user ruling R14), nothing to compare")
        return SKIP_RC
    return judge_bit_exact(run_child(args, "hash", forced=False), run_child(args, "hash", forced=True))


def gate_idle_memory(args):
    return idle_verdict([judge_idle_memory(run_child(args, "memory", forced=forced), args.tolerance_mib, forced)
                         for forced in forced_modes(args.system)])


def gate_transfer_bytes(args):
    return transfer_verdict(sum(judge_transfer(run_child(args, "transfer", forced=forced), forced,
                                               lambda payload: payload["files"]) for forced in forced_modes(args.system)))


def gate_all(args):
    runs = {forced: run_child(args, "all", forced=forced) for forced in forced_modes(args.system)}
    rcs = [transfer_verdict(sum(judge_transfer(run, forced, lambda payload: payload["transfer"])
                                for forced, run in runs.items())),
           idle_verdict([judge_idle_memory(run, args.tolerance_mib, forced) for forced, run in runs.items()])]
    if True in runs:
        rcs.append(judge_bit_exact(runs[False], runs[True]))
    return 1 if any(rc not in (0, SKIP_RC) for rc in rcs) else (SKIP_RC if SKIP_RC in rcs else 0)


GATES = {"bit-exact": gate_bit_exact, "idle-memory": gate_idle_memory,
         "transfer-bytes": gate_transfer_bytes, "all": gate_all}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("gate", nargs="?", choices=tuple(GATES))
    ap.add_argument("--worker", action="store_true")
    ap.add_argument("--mode", choices=("hash", "memory", "transfer", "all"))
    ap.add_argument("--corpus", nargs="+", default=CORPUS_DEFAULT, help="repo-relative files")
    ap.add_argument("--build-dir", default="native/build", help="repo-relative")
    ap.add_argument("--repeats", type=int, default=REPEATS_DEFAULT)
    ap.add_argument("--tolerance-mib", type=float, default=TOLERANCE_MIB_DEFAULT)
    args = ap.parse_args()
    args.system = platform.system()
    if args.worker:
        sys.exit(worker(args))
    if not args.gate:
        ap.error("gate required")
    if args.gate == "transfer-bytes":
        args.corpus = list(TRANSFER_FILES)
    missing = [f for f in args.corpus if not os.path.isfile(os.path.join(ROOT, f))]
    if missing or not os.path.isfile(library_path(args.build_dir)):
        print(f"GATE {args.gate} FAIL: missing input {missing or library_path(args.build_dir)}")
        sys.exit(1)
    sys.exit(GATES[args.gate](args))


if __name__ == "__main__":
    main()
