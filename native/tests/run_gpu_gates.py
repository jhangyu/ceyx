#!/usr/bin/env python3
"""Exit-code gates driven through the production C ABI of the decoder library.

Subcommands (each exits 0 = pass, 1 = fail, 77 = declared skip with reason):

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
  idle-memory   One child process: allocated-size floor before the first decode,
                decode burst, ceyx_native_idle_shrink(0), allocated size again.
                Pass iff after - floor <= --tolerance-mib (default 16).
                Allocated size = MTLDevice.currentAllocatedSize (Apple docs:
                the memory the GPU device allocated for the process). Hosts
                without an adapter for that query declare a skip.

The children are this same script with --worker, so the library is loaded in
the process whose allocations are measured.
"""
import argparse
import ctypes
import hashlib
import json
import os
import platform
import subprocess
import sys

SKIP_RC = 77
ENV_NAME = "CEYX_GPU_MEMORY_MODEL"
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
    lib.dng_free_result.argtypes = [ctypes.POINTER(DngResult)]
    lib.ceyx_native_idle_shrink.argtypes = [ctypes.c_int32, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int32]
    lib.ceyx_native_idle_shrink.restype = ctypes.c_int64
    lib.ceyx_native_release_gpu.argtypes = []
    lib.ceyx_native_release_gpu.restype = None
    return lib


def decode_file(lib, path):
    """Returns (rc, sha256 hex or None)."""
    width, height = ctypes.c_int32(), ctypes.c_int32()
    rc = lib.ceyx_probe_output_size(path.encode(), 0, ctypes.byref(width), ctypes.byref(height))
    if rc != 0 or width.value <= 0 or height.value <= 0:
        return rc or -1, None
    size = width.value * height.value * 4
    buffer = ctypes.create_string_buffer(size)
    result = lib.ceyx_decode_into_buffer(path.encode(), 0, buffer, size)
    rc = result.contents.error_code if result else -1
    lib.dng_free_result(result)
    return rc, (hashlib.sha256(buffer.raw).hexdigest() if rc == 0 else None)


class AllocatedSizeQuery:
    """Process GPU allocated bytes through the platform query, or None."""

    def __init__(self):
        self.device = None
        if platform.system() != "Darwin":
            return
        metal = ctypes.CDLL("/System/Library/Frameworks/Metal.framework/Metal")
        objc = ctypes.CDLL("/usr/lib/libobjc.A.dylib")
        metal.MTLCreateSystemDefaultDevice.restype = ctypes.c_void_p
        objc.sel_registerName.restype = ctypes.c_void_p
        objc.sel_registerName.argtypes = [ctypes.c_char_p]
        objc.objc_msgSend.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        objc.objc_msgSend.restype = ctypes.c_uint64
        self.device = metal.MTLCreateSystemDefaultDevice()
        self.objc = objc
        self.selector = objc.sel_registerName(b"currentAllocatedSize")

    def available(self):
        return bool(self.device)

    def bytes(self):
        return int(self.objc.objc_msgSend(self.device, self.selector))


def worker(args):
    lib = load_library(library_path(args.build_dir))
    files = [os.path.join(ROOT, f) for f in args.corpus]
    out = {"files": {}}
    if args.mode == "hash":
        for f in files:
            rc, digest = decode_file(lib, f)
            out["files"][f] = {"rc": rc, "sha256": digest}
    else:
        query = AllocatedSizeQuery()
        if not query.available():
            out["unavailable"] = f"no allocated-size adapter on {platform.system()}"
        else:
            out["floor_bytes"] = query.bytes()
            for _ in range(args.repeats):
                for f in files:
                    rc, _digest = decode_file(lib, f)
                    out["files"][f] = {"rc": rc}
            out["after_decode_bytes"] = query.bytes()
            out["shrink_released_bytes"] = lib.ceyx_native_idle_shrink(0, None, None, 0)
            out["after_idle_bytes"] = query.bytes()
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
    proc = subprocess.run(cmd, capture_output=True, text=True, env=env,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    payload = None
    for line in proc.stdout.splitlines():
        if line.startswith("WORKER_JSON="):
            payload = json.loads(line[len("WORKER_JSON="):])
    return proc.returncode, payload, proc.stderr


def gate_bit_exact(args):
    rc_n, natural, _err_n = run_child(args, "hash", forced=False)
    rc_f, forced, err_f = run_child(args, "hash", forced=True)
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
        elif a["sha256"] != b["sha256"]:
            print(f"GATE bit-exact FAIL: {f} output differs natural={a['sha256'][:16]} forced={b['sha256'][:16]}")
            bad += 1
        else:
            print(f"bit-exact {f} identical {a['sha256'][:16]}")
    print(f"GATE bit-exact {'FAIL' if bad else 'PASS'} files={len(natural['files'])} differing={bad}")
    return 1 if bad else 0


def gate_idle_memory(args):
    rc, payload, err = run_child(args, "memory", forced=False)
    if rc != 0 or payload is None:
        print(f"GATE idle-memory FAIL: worker crashed rc={rc}\n{err[-2000:]}")
        return 1
    if "unavailable" in payload:
        print(f"GATE idle-memory SKIP: {payload['unavailable']}")
        return SKIP_RC
    if any(v["rc"] != 0 for v in payload["files"].values()):
        print(f"GATE idle-memory FAIL: a decode failed {payload['files']}")
        return 1
    mib = 1 << 20
    floor, peak, after = payload["floor_bytes"], payload["after_decode_bytes"], payload["after_idle_bytes"]
    print(f"idle-memory floor={floor / mib:.1f}MiB after_decode={peak / mib:.1f}MiB "
          f"after_idle={after / mib:.1f}MiB shrink_released={payload['shrink_released_bytes'] / mib:.1f}MiB")
    if peak <= floor:
        print("GATE idle-memory FAIL: allocated size did not rise during decodes - instrument cannot see the allocation")
        return 1
    over = (after - floor) / mib
    ok = over <= args.tolerance_mib
    print(f"GATE idle-memory {'PASS' if ok else 'FAIL'}: residual {over:.1f}MiB, tolerance {args.tolerance_mib}MiB")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("gate", nargs="?", choices=("bit-exact", "idle-memory"))
    ap.add_argument("--worker", action="store_true")
    ap.add_argument("--mode", choices=("hash", "memory"))
    ap.add_argument("--corpus", nargs="+", default=CORPUS_DEFAULT, help="repo-relative files")
    ap.add_argument("--build-dir", default="native/build", help="repo-relative")
    ap.add_argument("--repeats", type=int, default=REPEATS_DEFAULT)
    ap.add_argument("--tolerance-mib", type=float, default=TOLERANCE_MIB_DEFAULT)
    args = ap.parse_args()
    if args.worker:
        sys.exit(worker(args))
    if not args.gate:
        ap.error("gate required")
    missing = [f for f in args.corpus if not os.path.isfile(os.path.join(ROOT, f))]
    if missing or not os.path.isfile(library_path(args.build_dir)):
        print(f"GATE {args.gate} FAIL: missing input {missing or library_path(args.build_dir)}")
        sys.exit(1)
    sys.exit({"bit-exact": gate_bit_exact, "idle-memory": gate_idle_memory}[args.gate](args))


if __name__ == "__main__":
    main()
