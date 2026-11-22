#!/usr/bin/env python3
"""Generate the Phase 24 float / uint32 DNG sample set listed in phase24_samples.json.

  python3 native/tools/samples/make_phase24_samples.py --tool native/build/dng_sample_tool \
      --out artifacts/phase24-samples [--verify] [--sha-out FILE]

Steps: (1) run make_edge_samples.py into <out>/generated, copy the manifest's edge files
into <out>; (2) run `dng_sample_tool convert` for every manifest "converted" entry;
(3) with --verify run `dng_sample_tool verify` on every manifest file. Every line goes to
<out>/generate.log. --sha-out writes `sha256  file` for every manifest file (sorted), so two
runs can be compared. Exit code is non-zero when any step fails.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPOSITORY_ROOT = HERE.parents[2]  # native/tools/samples -> repository root
MANIFEST = HERE / "phase24_samples.json"
EDGE_GENERATOR = HERE / "make_edge_samples.py"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)  # Windows: no console window per child


class Log:
    def __init__(self, path):
        self.handle = open(path, "w", encoding="utf-8")

    def line(self, text):
        self.handle.write(text + "\n")
        self.handle.flush()

    def close(self):
        self.handle.close()


def run(command, log):
    log.line("$ " + " ".join(str(part) for part in command))
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True,
                            creationflags=NO_WINDOW)
    for stream in (result.stdout, result.stderr):
        for text in stream.splitlines():
            log.line(text)
    log.line("RC=%d" % result.returncode)
    return result.returncode


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tool", required=True, type=Path, help="built dng_sample_tool")
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--sha-out", type=Path)
    args = parser.parse_args()

    manifest = json.loads(MANIFEST.read_text())
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    log = Log(out / "generate.log")
    failures = 0

    generated = out / "generated"
    failures += run([sys.executable, EDGE_GENERATOR, generated], log) != 0
    for entry in manifest["edge"]:
        shutil.copyfile(generated / entry["file"], out / entry["file"])

    for entry in manifest["converted"]:
        command = [args.tool, "convert", "--in", REPOSITORY_ROOT / manifest["sources"][entry["source"]],
                   "--out", out / entry["file"], "--format", entry["format"],
                   "--compression", entry["compression"]]
        if entry["drop_opcodelist3"]:
            command.append("--drop-opcodelist3")
        failures += run(command, log) != 0

    files = [entry["file"] for entry in manifest["converted"] + manifest["edge"]]
    if args.verify:
        failures += run([args.tool, "verify"] + [out / name for name in files], log) != 0
    if args.sha_out:
        args.sha_out.write_text("".join("%s  %s\n" % (sha256(out / name), name) for name in sorted(files)))
    log.line("files=%d failures=%d" % (len(files), failures))
    log.close()
    print("files=%d failures=%d log=%s" % (len(files), failures, out / "generate.log"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
