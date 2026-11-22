#!/usr/bin/env python3
"""Precompile the Metal kernels of Halide AOT archives into embedded metallibs.

WHY
---
Halide's Metal runtime (v21, still in v22.1.0) compiles each AOT pipeline's kernel module from
Metal Shading Language source the first time the pipeline runs in a process
(runtime metal.cpp: halide_metal_initialize_kernels -> new_library_with_source
-> newLibraryWithSource:options:error:). With the macOS Metal cache cold that
costs hundreds of milliseconds to seconds per decode route. This script moves
that compilation to build time: every AOT archive's kernel source is compiled
with the offline Metal toolchain (`xcrun metal`, `xcrun metallib`) and the
resulting metallibs are written into one generated C++ source as byte arrays.
src/pipeline/metal_kernel_library_loader.cpp replaces the runtime's
new_library_with_source with a lookup in that table (newLibraryWithData).

HOW THE SOURCE IS FOUND
-----------------------
Halide stores a pipeline's Metal source in its object file as the local
constant symbol `l_metal_gpu_source_kernels.data` (NUL-terminated text; the
runtime receives it with source_size = text length + 1). The archive members
are read directly (BSD `ar` format, 64-bit Mach-O), so no build product other
than the archives themselves is needed -- the same code path works for the
native build and for a cross build linking prebuilt archives.

Table key: FNV-1a 64 of the exact (source, source_size) bytes the runtime is
handed, plus source_size. An archive without a Metal kernel module contributes
nothing; no archive at all with one is an error.

Usage:
  build_metal_kernel_libraries.py --output <file.cpp> --work-dir <dir>
      --deployment-target <macOS version> <archive> [<archive> ...]
Exit 0 = table written; any failure exits non-zero naming the archive/step.
"""

import argparse
import concurrent.futures
import hashlib
import os
import struct
import subprocess
import sys

ARCHIVE_MAGIC = b"!<arch>\n"
ARCHIVE_HEADER_SIZE = 60
MACHO_64_MAGIC = 0xFEEDFACF
MACHO_64_HEADER_SIZE = 32
LOAD_COMMAND_SEGMENT_64 = 0x19
LOAD_COMMAND_SYMBOL_TABLE = 0x2
SEGMENT_64_COMMAND_SIZE = 72
SECTION_64_SIZE = 80
SYMBOL_ENTRY_64_SIZE = 16
SOURCE_SYMBOL_NAME = b"l_metal_gpu_source_kernels.data"
FNV_OFFSET_BASIS = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3
BYTES_PER_GENERATED_LINE = 24


def fail(message):
    print(f"build_metal_kernel_libraries: {message}", file=sys.stderr)
    sys.exit(1)


def fnv1a_64(data):
    value = FNV_OFFSET_BASIS
    for byte in data:
        value = ((value ^ byte) * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return value


def archive_members(path):
    with open(path, "rb") as archive_file:
        data = archive_file.read()
    if not data.startswith(ARCHIVE_MAGIC):
        fail(f"{path}: expected an ar archive (magic {ARCHIVE_MAGIC!r}), found {data[:8]!r}")
    offset = len(ARCHIVE_MAGIC)
    while offset < len(data):
        header = data[offset:offset + ARCHIVE_HEADER_SIZE]
        name = header[0:16].decode("ascii").strip()
        size = int(header[48:58].decode("ascii").strip())
        body = data[offset + ARCHIVE_HEADER_SIZE:offset + ARCHIVE_HEADER_SIZE + size]
        if name.startswith("#1/"):
            name_length = int(name[3:])
            name = body[:name_length].rstrip(b"\0").decode("utf-8")
            body = body[name_length:]
        yield name, body
        offset += ARCHIVE_HEADER_SIZE + size + (size % 2)


def metal_sources_in_object(object_data):
    """Return the NUL-terminated Metal source(s) of one Mach-O object."""
    if len(object_data) < MACHO_64_HEADER_SIZE or struct.unpack_from("<I", object_data, 0)[0] != MACHO_64_MAGIC:
        return []
    command_count = struct.unpack_from("<I", object_data, 16)[0]
    sections = []
    symbol_table = None
    offset = MACHO_64_HEADER_SIZE
    for _ in range(command_count):
        command, command_size = struct.unpack_from("<II", object_data, offset)
        if command == LOAD_COMMAND_SEGMENT_64:
            section_count = struct.unpack_from("<I", object_data, offset + 64)[0]
            for index in range(section_count):
                section_offset = offset + SEGMENT_64_COMMAND_SIZE + index * SECTION_64_SIZE
                address, size, file_offset = struct.unpack_from("<QQI", object_data, section_offset + 32)
                sections.append((address, size, file_offset))
        elif command == LOAD_COMMAND_SYMBOL_TABLE:
            symbol_table = struct.unpack_from("<IIII", object_data, offset + 8)
        offset += command_size
    if symbol_table is None:
        return []
    symbol_offset, symbol_count, string_offset, _ = symbol_table
    sources = []
    for index in range(symbol_count):
        string_index, _, section_number, _, value = struct.unpack_from(
            "<IBBHQ", object_data, symbol_offset + index * SYMBOL_ENTRY_64_SIZE)
        name_start = string_offset + string_index
        name = object_data[name_start:object_data.index(b"\0", name_start)]
        if name != SOURCE_SYMBOL_NAME:
            continue
        address, size, file_offset = sections[section_number - 1]
        start = file_offset + (value - address)
        end = object_data.index(b"\0", start, file_offset + size)
        sources.append(object_data[start:end + 1])
    return sources


def run_tool(command, archive):
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        fail(f"{archive}: `{' '.join(command)}` exited {result.returncode}:\n{result.stdout}{result.stderr}")


def toolchain_digest(deployment_target):
    """Cache-key part for everything but the source: deployment target and Metal compiler version."""
    result = subprocess.run(["xcrun", "-sdk", "macosx", "metal", "--version"], capture_output=True, text=True)
    if result.returncode != 0:
        fail(f"`xcrun -sdk macosx metal --version` exited {result.returncode}:\n{result.stdout}{result.stderr}")
    return hashlib.sha256(f"{deployment_target}\n{result.stdout}".encode()).hexdigest()[:16]


def compile_metallib(source, key, work_dir, toolchain, deployment_target, archive):
    """Return the metallib bytes, reusing the work-dir cache entry of this source and toolchain."""
    cache_name = f"cache_{key[0]:016x}_{key[1]}_{toolchain}"
    library_path = os.path.join(work_dir, f"{cache_name}.metallib")
    if not os.path.exists(library_path):
        source_path = os.path.join(work_dir, f"{cache_name}.metal")
        air_path = os.path.join(work_dir, f"{cache_name}.air")
        temporary_path = f"{library_path}.tmp"
        with open(source_path, "wb") as source_file:
            source_file.write(source[:-1])
        # -fno-fast-math matches the runtime's MTLCompileOptions (setFastMathEnabled: false).
        run_tool(["xcrun", "-sdk", "macosx", "metal", "-c", "-fno-fast-math",
                  f"-mmacosx-version-min={deployment_target}", "-o", air_path, source_path], archive)
        run_tool(["xcrun", "-sdk", "macosx", "metallib", "-o", temporary_path, air_path], archive)
        os.replace(temporary_path, library_path)
    with open(library_path, "rb") as library_file:
        return library_file.read()


def byte_array_lines(data):
    for start in range(0, len(data), BYTES_PER_GENERATED_LINE):
        yield "    " + ",".join(str(byte) for byte in data[start:start + BYTES_PER_GENERATED_LINE]) + ","


def main():
    parser = argparse.ArgumentParser(
        description="Precompile the Metal kernels of Halide AOT archives into embedded metallibs.")
    parser.add_argument("--output", required=True)
    parser.add_argument("--work-dir", required=True)
    parser.add_argument("--deployment-target", required=True)
    parser.add_argument("archives", nargs="+")
    arguments = parser.parse_args()
    os.makedirs(arguments.work_dir, exist_ok=True)

    jobs = []
    seen_keys = set()
    for archive in arguments.archives:
        stem_base = os.path.splitext(os.path.basename(archive))[0]
        for member_name, member_data in archive_members(archive):
            for source in metal_sources_in_object(member_data):
                key = (fnv1a_64(source), len(source))
                if key in seen_keys:
                    continue
                seen_keys.add(key)
                jobs.append((key, f"{stem_base}_{len(jobs)}", source, f"{archive}({member_name})"))
    toolchain = toolchain_digest(arguments.deployment_target)
    # Distinct sources have distinct cache files, so the compiles are independent.
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count()) as executor:
        futures = [executor.submit(compile_metallib, source, key, arguments.work_dir, toolchain,
                                   arguments.deployment_target, label)
                   for key, _, source, label in jobs]
        # result() in job order keeps the entry order deterministic.
        entries = [(key, stem, future.result()) for (key, stem, _, _), future in zip(jobs, futures)]
    if not entries:
        fail(f"no Metal kernel source found in {len(arguments.archives)} archive(s): {arguments.archives}")

    lines = [
        "// GENERATED by native/scripts/build_metal_kernel_libraries.py -- do not edit.",
        "#include \"metal_kernel_libraries.h\"",
        "",
        "namespace {",
    ]
    for _, stem, library in entries:
        lines.append(f"const unsigned char {stem}_metallib[] = {{")
        lines.extend(byte_array_lines(library))
        lines.append("};")
    lines += ["}  // namespace", "", "extern const MetalKernelLibrary ceyx_metal_kernel_libraries[] = {"]
    for (source_hash, source_size), stem, _ in entries:
        lines.append(f"    {{0x{source_hash:016x}ull, {source_size}u, {stem}_metallib, sizeof({stem}_metallib)}},")
    lines += ["};", f"extern const size_t ceyx_metal_kernel_library_count = {len(entries)};", ""]
    temporary_path = arguments.output + ".tmp"
    with open(temporary_path, "w") as output_file:
        output_file.write("\n".join(lines))
    os.replace(temporary_path, arguments.output)
    print(f"build_metal_kernel_libraries: {len(entries)} metallib(s) -> {arguments.output}")


if __name__ == "__main__":
    main()
