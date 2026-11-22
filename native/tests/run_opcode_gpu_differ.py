#!/usr/bin/env python3
"""Opcode GPU regression case: write small synthetic DNGs that carry an OpcodeList,
run dng_opcode_gpu_differ on them and require GPU output == Adobe DNG SDK output.

Stdlib only, deterministic, no files read apart from the differ binary. Byte layouts
follow the vendored Adobe DNG SDK reader (native/third_party/dng_sdk/source):
opcode list = dng_opcode_list::Parse, area spec = dng_area_spec::GetData, payloads =
the dng_stream constructors of each opcode class. Every list is written the way the
SDK re-spools it. The sample set is ROWS below: each row must stay green on the GPU.

Usage: run_opcode_gpu_differ.py <differ binary> <work directory>
       run_opcode_gpu_differ.py --stage3-samples <directory>   (writes the Stage 3 manifest of STAGE3_BASES only)
Exit 0 = every row differ=0, 1 = anything else (missing binary included).
"""
import json
import struct
import subprocess
import sys
from pathlib import Path

REQUIRED_SUMMARY_FIELDS = ("errors=0", "blind=0")
OPCODE_IDS = {"WarpRectilinear": 1, "FixVignetteRadial": 3, "FixBadPixelsConstant": 4, "FixBadPixelsList": 5,
              "TrimBounds": 6, "MapTable": 7, "MapPolynomial": 8, "GainMap": 9, "DeltaPerRow": 10,
              "DeltaPerColumn": 11, "ScalePerRow": 12, "ScalePerColumn": 13}
DNG_VERSION_1_3 = 0x01030000
OPCODE_LIST_TAGS = {1: 51008, 2: 51009}
LIST_TWO_ROWS_FILE = Path(__file__).with_name("opcode_gpu_list2_rows.json")
TIFF_BYTE, TIFF_ASCII, TIFF_SHORT, TIFF_LONG, TIFF_RATIONAL, TIFF_UNDEFINED, TIFF_SRATIONAL = 1, 2, 3, 4, 5, 7, 10
PHOTOMETRIC_CFA, PHOTOMETRIC_LINEAR_RAW = 32803, 34892
RATIONAL_DENOMINATOR = 10000
COLOR_MATRIX_1 = (3.2406, -1.5372, -0.4986, -0.9689, 1.8758, 0.0415, 0.0557, -0.2040, 1.0570)
AS_SHOT_NEUTRAL = (0.5, 1.0, 0.7)
BAYER_RGGB = (0, 1, 1, 2)
RGB_COLORS = (0, 1, 2)  # CFAPlaneColor keys: 0 R, 1 G, 2 B, 3 C, 4 M, 5 Y
# ColorMatrix1 / AsShotNeutral for 4 colour planes: the 3-colour values plus a fourth matrix row and neutral entry.
COLOR_MATRIX_1_FOUR_PLANES = COLOR_MATRIX_1 + (0.3, 0.4, 0.3)
AS_SHOT_NEUTRAL_FOUR_PLANES = AS_SHOT_NEUTRAL + (0.8,)
# 6x6 X-Trans repeat (0 R, 1 G, 2 B): 20 G, 8 R, 8 B.
XTRANS_PATTERN = (1, 2, 1, 1, 0, 1,
                  0, 1, 0, 2, 1, 2,
                  1, 2, 1, 1, 0, 1,
                  1, 0, 1, 1, 2, 1,
                  2, 1, 2, 0, 1, 0,
                  1, 0, 1, 1, 2, 1)
# Sizes avoid multiples of the GPU granules; bayer height > 130 so the SDK's 64-row
# FixBadPixelsConstant band edges (rows 62-65, 126-129) exist.
BASES = {
    "bayer16": dict(bits=16, width=150, height=134, planes=1, cfa=True, active_area=(2, 2, 132, 148),
                    black=256, white=4095, low=64, high=4095, seed=0x0B16),
    "bayer8": dict(bits=8, width=52, height=38, planes=1, cfa=True, active_area=(2, 2, 36, 50),
                   black=4, white=255, low=8, high=250, seed=0x0B08),
    # Opcode list 2 rows: Stage 1 is already full range (black 0, white 65535), so Stage 2 equals Stage 1.
    "c16": dict(bits=16, width=150, height=134, planes=1, cfa=True, active_area=None,
                black=0, white=65535, low=64, high=65471, seed=0x5EED + 1),
    "lr16": dict(bits=16, width=64, height=48, planes=3, cfa=False, active_area=None,
                 black=0, white=65535, low=64, high=65471, seed=0x5EED + 6),
    "linear": dict(bits=16, width=64, height=48, planes=3, cfa=False, active_area=None,
                   black=256, white=4095, low=64, high=4095, seed=0x0A03),
    # Stage 3 only bases (stage3_rows): 6x6 X-Trans, 2x2 four-colour CFA, four-plane LinearRaw. Sizes and active
    # areas avoid multiples of the repeat so every CFA phase and a non-zero active-area origin are exercised.
    # pattern = (rows, columns, entries as colour keys, which the SDK matches against colors); colors = CFAPlaneColor.
    "cfa6": dict(bits=16, width=100, height=82, planes=1, cfa=True, active_area=(3, 5, 79, 97),
                 pattern=(6, 6, XTRANS_PATTERN), colors=RGB_COLORS,
                 black=256, white=4095, low=64, high=4095, seed=0x0C06),
    "cfa6_odd": dict(bits=16, width=61, height=47, planes=1, cfa=True, active_area=(1, 2, 45, 59),
                     pattern=(6, 6, XTRANS_PATTERN), colors=RGB_COLORS,
                     black=256, white=4095, low=64, high=4095, seed=0x0C07),
    # CYGM: CFAPlaneColor [C, Y, G, M], 2x2 pattern C Y / G M.
    "cfa4": dict(bits=16, width=90, height=70, planes=1, cfa=True, active_area=(3, 1, 67, 85),
                 pattern=(2, 2, (3, 5, 1, 4)), colors=(3, 5, 1, 4),
                 black=256, white=4095, low=64, high=4095, seed=0x0C04),
    # RGBE: the fourth key is the lowest unused key (3), as dng_mosaic_info.cpp:1440-1445 picks; pattern R G / E B.
    "cfa4rgbe": dict(bits=16, width=74, height=58, planes=1, cfa=True, active_area=(1, 3, 57, 73),
                     pattern=(2, 2, (0, 1, 3, 2)), colors=(0, 1, 2, 3),
                     black=256, white=4095, low=64, high=4095, seed=0x0C05),
    "lr16x4": dict(bits=16, width=64, height=48, planes=4, cfa=False, active_area=None,
                   black=256, white=4095, low=64, high=4095, seed=0x0A04),
}
STAGE3_BASES = ("bayer16", "c16", "cfa6", "cfa6_odd", "cfa4", "cfa4rgbe", "lr16x4")


# ---------------------------------------------------------------- opcode payloads

def area_spec(top, left, bottom, right, plane=0, planes=1, row_pitch=1, column_pitch=1):
    return struct.pack(">iiiiIIII", top, left, bottom, right, plane, planes, row_pitch, column_pitch)


def divide_up(numerator, denominator):
    return (numerator + denominator - 1) // denominator


def opcode(kind, payload):
    return dict(id=OPCODE_IDS[kind], payload=payload)


def float32_exact(values):
    return [struct.unpack(">f", struct.pack(">f", value))[0] for value in values]


def fix_bad_pixels_constant(constant, bayer_phase):
    return opcode("FixBadPixelsConstant", struct.pack(">II", constant, bayer_phase))


def fix_bad_pixels_list(bayer_phase, points, rectangles):
    points, rectangles = sorted(points), sorted(rectangles)  # the SDK constructor sorts both
    payload = struct.pack(">III", bayer_phase, len(points), len(rectangles))
    payload += b"".join(struct.pack(">ii", *point) for point in points)
    payload += b"".join(struct.pack(">iiii", *rectangle) for rectangle in rectangles)
    return opcode("FixBadPixelsList", payload)


def trim_bounds(top, left, bottom, right):
    return opcode("TrimBounds", struct.pack(">iiii", top, left, bottom, right))


def map_table(area, table):
    return opcode("MapTable", area + struct.pack(">I", len(table)) + struct.pack(">%dH" % len(table), *table))


def map_polynomial(area, coefficients):
    return opcode("MapPolynomial", area + struct.pack(">I", len(coefficients) - 1)
                  + struct.pack(">%dd" % len(coefficients), *coefficients))


def per_line_table(kind, area, values):
    values = float32_exact(values)
    return opcode(kind, area + struct.pack(">I", len(values)) + struct.pack(">%df" % len(values), *values))


def gain_map(area, points_vertical, points_horizontal, spacing, origin, map_planes, gains):
    # dng_gain_map::GetStream forces spacing 1 / origin 0 on a one-point axis.
    assert len(gains) == points_vertical * points_horizontal * map_planes
    payload = area + struct.pack(">II", points_vertical, points_horizontal)
    payload += struct.pack(">dddd", *spacing, *origin) + struct.pack(">I", map_planes)
    return opcode("GainMap", payload + struct.pack(">%df" % len(gains), *float32_exact(gains)))


def warp_rectilinear(plane_parameters, center_horizontal, center_vertical):
    payload = struct.pack(">I", len(plane_parameters))
    for parameters in plane_parameters:
        assert len(parameters) == 6  # kr0..kr3, kt0, kt1
        payload += struct.pack(">6d", *parameters)
    return opcode("WarpRectilinear", payload + struct.pack(">dd", center_horizontal, center_vertical))


def fix_vignette_radial(terms, center_horizontal, center_vertical):
    assert len(terms) == 5
    return opcode("FixVignetteRadial", struct.pack(">5d", *terms) + struct.pack(">dd", center_horizontal, center_vertical))


def opcode_list_bytes(opcodes):
    blob = struct.pack(">I", len(opcodes))
    for entry in opcodes:
        blob += struct.pack(">IIII", entry["id"], DNG_VERSION_1_3, 0, len(entry["payload"])) + entry["payload"]
    return blob


# ---------------------------------------------------------------- rows

def full_area(base, plane=0):
    return area_spec(0, 0, base["height"], base["width"], plane, base["planes"])


def build_rows():
    bayer, bayer8, linear = BASES["bayer16"], BASES["bayer8"], BASES["linear"]
    height, width = bayer["height"], bayer["width"]
    shift_table = [index + 1 for index in range(4096)]
    list_points, list_rectangles = [(50, 50), (0, 75), (30, 30), (30, 31), (62, 83)], [(60, 75, 64, 81), (10, 90, 124, 91)]
    # (base, variant, opcodes, defects planted as zeros (constant, or (points, rectangles)) or None, default crop)
    return [
        ("bayer16", "fix_bad_pixels_constant_phase1", [fix_bad_pixels_constant(0, 1)], 0, None),
        ("bayer16", "fix_bad_pixels_list_mixed_phase2", [fix_bad_pixels_list(2, list_points, list_rectangles)],
         (list_points, list_rectangles), None),
        ("bayer16", "trim_bounds_interior", [trim_bounds(10, 12, 120, 140)], None, (2, 2, 122, 102)),
        ("bayer16", "map_table_shift_plus_one", [map_table(full_area(bayer), shift_table)], None, None),
        ("bayer16", "map_table_pitch2_one_colour",
         [map_table(area_spec(1, 1, height, width, 0, 1, 2, 2), shift_table)], None, None),
        ("bayer16", "map_polynomial_degree3", [map_polynomial(full_area(bayer), (0.0005, 0.9, 2.0, -3.0))], None, None),
        ("bayer16", "delta_per_row_pitch2",
         [per_line_table("DeltaPerRow", area_spec(0, 0, height, width, 0, 1, 2, 1),
                         [-25.5 - (index % 7) for index in range(divide_up(height, 2))])], None, None),
        ("bayer16", "scale_per_column_pitch2",
         [per_line_table("ScalePerColumn", area_spec(0, 1, height, width, 0, 1, 2, 2),
                         [0.5 + 0.01 * index for index in range(divide_up(width - 1, 2))])], None, None),
        ("bayer16", "gain_map_2x3",
         [gain_map(full_area(bayer), 2, 3, (1.0, 0.5), (0.0, 0.0), 1, [1.0, 1.2, 1.4, 0.8, 1.1, 1.6])], None, None),
        ("bayer16", "fix_vignette_radial",
         [fix_vignette_radial((0.4, -0.2, 0.1, 0.0, 0.0), 0.5, 0.5)], None, None),
        ("bayer16", "warp_rectilinear_one_plane",
         [warp_rectilinear([(1.0, 0.02, -0.01, 0.005, 0.001, -0.001)], 0.5, 0.5)], None, None),
        ("bayer16", "four_opcode_chain",
         [fix_bad_pixels_constant(0, 0), map_table(full_area(bayer), shift_table), trim_bounds(10, 12, 120, 140),
          per_line_table("DeltaPerRow", area_spec(0, 0, 110, 128),
                         [37.0 + (index % 5) for index in range(110)])], 0, None),
        ("bayer8", "map_table_shift_plus_one", [map_table(full_area(bayer8), [min(index + 1, 255) for index in range(256)])],
         None, None),
        ("bayer8", "scale_per_column", [per_line_table("ScalePerColumn", full_area(bayer8), [1.25] * bayer8["width"])],
         None, None),
        ("bayer8", "gain_map_2x3",
         [gain_map(full_area(bayer8), 2, 3, (1.0, 0.5), (0.0, 0.0), 1, [1.0, 1.2, 1.4, 0.8, 1.1, 1.6])], None, None),
        ("bayer8", "fix_vignette_radial", [fix_vignette_radial((0.4, -0.2, 0.1, 0.0, 0.0), 0.5, 0.5)], None, None),
        ("bayer8", "trim_bounds_interior", [trim_bounds(4, 6, 34, 46)], None, None),
        ("linear", "map_table_three_planes", [map_table(full_area(linear), shift_table)], None, None),
        ("linear", "gain_map_three_map_planes",
         [gain_map(full_area(linear), 2, 2, (1.0, 1.0), (0.0, 0.0), 3,
                   [1.0 + 0.05 * index for index in range(12)])], None, None),
        ("linear", "warp_rectilinear_three_planes",
         [warp_rectilinear([(1.0, 0.02, -0.01, 0.005, 0.001, -0.001)] * 3, 0.5, 0.5)], None, None),
    ]


# ---------------------------------------------------------------- pixels

def base_samples(base):
    """Seeded xorshift32 content in [low, high]; own generator so output never depends on the Python version."""
    state = base["seed"]
    span = base["high"] - base["low"] + 1
    values = []
    for _ in range(base["width"] * base["height"] * base["planes"]):
        state ^= (state << 13) & 0xFFFFFFFF
        state ^= state >> 17
        state ^= (state << 5) & 0xFFFFFFFF
        values.append(base["low"] + state % span)
    return values


def plant_constant_defects(samples, base, constant):
    """Samples equal to the FixBadPixelsConstant constant, near corners, adjacent pairs and the SDK band edges."""
    height, width = base["height"], base["width"]
    for row, column in ((0, 0), (height - 1, width - 1), (1, width // 3), (height // 2, width // 3),
                        (height // 2, width // 3 + 1), (63, 20), (64, 22), (127, 100), (128, 103)):
        samples[(row * width + column) * base["planes"]] = constant


def plant_listed_defects(samples, base, points, rectangles):
    """Zero the points and rectangles a FixBadPixelsList names."""
    width = base["width"]
    for row, column in points:
        samples[row * width + column] = 0
    for top, left, bottom, right in rectangles:
        for row in range(top, bottom):
            for column in range(left, right):
                samples[row * width + column] = 0


# ---------------------------------------------------------------- TIFF/DNG container

def rational_pairs(values):
    return [part for value in values for part in (int(round(value * RATIONAL_DENOMINATOR)), RATIONAL_DENOMINATOR)]


def encode_tag_values(tag_type, values):
    if tag_type in (TIFF_BYTE, TIFF_UNDEFINED, TIFF_ASCII):
        return bytes(values)
    code = {TIFF_SHORT: "H", TIFF_LONG: "I", TIFF_RATIONAL: "I", TIFF_SRATIONAL: "i"}[tag_type]
    return struct.pack("<%d%s" % (len(values), code), *values)


def tag_count(tag_type, values):
    return len(values) // 2 if tag_type in (TIFF_RATIONAL, TIFF_SRATIONAL) else len(values)


def build_dng(base, samples, opcode_blob, list_number, crop):
    """opcode_blob None = no opcode list tag."""
    width, height, planes = base["width"], base["height"], base["planes"]
    colors = base.get("colors", RGB_COLORS)
    color_planes = len(colors) if base["cfa"] else planes
    four = color_planes == 4
    pixel_bytes = struct.pack("<%d%s" % (len(samples), {8: "B", 16: "H"}[base["bits"]]), *samples)
    tags = [
        (254, TIFF_LONG, [0]), (256, TIFF_LONG, [width]), (257, TIFF_LONG, [height]),
        (258, TIFF_SHORT, [base["bits"]] * planes), (259, TIFF_SHORT, [1]),
        (262, TIFF_SHORT, [PHOTOMETRIC_CFA if base["cfa"] else PHOTOMETRIC_LINEAR_RAW]),
        (273, TIFF_LONG, [0]),  # strip offset, patched below
        (274, TIFF_SHORT, [1]), (277, TIFF_SHORT, [planes]), (278, TIFF_LONG, [height]),
        (279, TIFF_LONG, [len(pixel_bytes)]), (284, TIFF_SHORT, [1]),
        (50706, TIFF_BYTE, [1, 4, 0, 0]), (50707, TIFF_BYTE, [1, 3, 0, 0]),
        (50708, TIFF_ASCII, list(b"Ceyx Synthetic OpcodeList\0")),
        (50714, TIFF_LONG, [base["black"]] * planes), (50717, TIFF_LONG, [base["white"]] * planes),
        (50721, TIFF_SRATIONAL, rational_pairs(COLOR_MATRIX_1_FOUR_PLANES if four else COLOR_MATRIX_1)),
        (50728, TIFF_RATIONAL, rational_pairs(AS_SHOT_NEUTRAL_FOUR_PLANES if four else AS_SHOT_NEUTRAL)),
        (50778, TIFF_SHORT, [21]),  # CalibrationIlluminant1 = D65
    ]
    if opcode_blob is not None:
        tags.append((OPCODE_LIST_TAGS[list_number], TIFF_UNDEFINED, list(opcode_blob)))
    if base["cfa"]:
        pattern_rows, pattern_columns, pattern = base.get("pattern", (2, 2, BAYER_RGGB))
        tags += [(33421, TIFF_SHORT, [pattern_rows, pattern_columns]), (33422, TIFF_BYTE, list(pattern)),
                 (50710, TIFF_BYTE, list(colors)), (50711, TIFF_SHORT, [1])]
    if base["active_area"]:
        tags.append((50829, TIFF_LONG, list(base["active_area"])))
    if crop:
        tags += [(50719, TIFF_LONG, [crop[0], crop[1]]), (50720, TIFF_LONG, [crop[2], crop[3]])]
    tags.sort(key=lambda entry: entry[0])
    assert len({entry[0] for entry in tags}) == len(tags), "duplicate tag"

    data_offset = 8 + 2 + 12 * len(tags) + 4
    out_of_line = bytearray()
    entries = []
    for tag, tag_type, values in tags:
        value_bytes = encode_tag_values(tag_type, values)
        if len(value_bytes) <= 4:
            entries.append((tag, tag_type, tag_count(tag_type, values), value_bytes.ljust(4, b"\0")))
        else:
            entries.append((tag, tag_type, tag_count(tag_type, values), struct.pack("<I", data_offset + len(out_of_line))))
            out_of_line += value_bytes + b"\0" * (-len(value_bytes) % 4)
    strip_offset = data_offset + len(out_of_line)
    ifd = bytearray(struct.pack("<H", len(entries)))
    for tag, tag_type, count, value_field in entries:
        if tag == 273:
            value_field = struct.pack("<I", strip_offset)
        ifd += struct.pack("<HHI", tag, tag_type, count) + value_field
    ifd += struct.pack("<I", 0)
    return b"II*\0" + struct.pack("<I", 8) + bytes(ifd) + bytes(out_of_line) + pixel_bytes


def list_two_rows():
    """Rows of the OpcodeList2 session: (base, variant, list tag bytes, planted defects, expected)."""
    rows = []
    for entry in json.loads(LIST_TWO_ROWS_FILE.read_text())["rows"]:
        plant = entry["plant"]
        if plant and "constant" in plant:
            plant = plant["constant"]
        elif plant:
            plant = ([tuple(point) for point in plant["points"]], [tuple(rect) for rect in plant["rectangles"]])
        rows.append((entry["base"], "list2_%s_%s" % (entry["kind"], entry["name"]),
                     bytes.fromhex(entry["list_blob_hex"]), plant, entry["expected"]))
    return rows


def write_samples(directory):
    """Returns (manifest path, row count, rows the SDK accepts)."""
    directory.mkdir(parents=True, exist_ok=True)
    rows = [(base_name, variant, opcode_list_bytes(opcodes), plant, "ok", crop, 1)
            for base_name, variant, opcodes, plant, crop in build_rows()]
    rows += [(base_name, variant, blob, plant, expected, None, 2)
             for base_name, variant, blob, plant, expected in list_two_rows()]
    manifest = []
    for base_name, variant, blob, plant, expected, crop, list_number in rows:
        base = BASES[base_name]
        samples = base_samples(base)
        if isinstance(plant, int):
            plant_constant_defects(samples, base, plant)
        elif plant:
            plant_listed_defects(samples, base, *plant)
        name = "%s__%s.dng" % (base_name, variant)
        (directory / name).write_bytes(build_dng(base, samples, blob, list_number, crop))
        manifest.append(dict(file=name, list=list_number, expected=expected))
    manifest_path = directory / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=1) + "\n")
    return manifest_path, len(manifest), sum(1 for row in manifest if row["expected"] == "ok")


def write_stage3_samples(directory):
    """Stage 3 manifest (no opcode payload) over STAGE3_BASES: `differ stage3 <manifest>`. Returns (manifest path, rows)."""
    directory.mkdir(parents=True, exist_ok=True)
    manifest = []
    for base_name in STAGE3_BASES:
        base = BASES[base_name]
        name = "%s.dng" % base_name
        (directory / name).write_bytes(build_dng(base, base_samples(base), None, 0, None))
        manifest.append(dict(file=name, expected="ok"))
    manifest_path = directory / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=1) + "\n")
    return manifest_path, len(manifest)


def main(argv):
    if len(argv) == 3 and argv[1] == "--stage3-samples":
        manifest_path, row_count = write_stage3_samples(Path(argv[2]))
        print("manifest=%s rows=%d" % (manifest_path, row_count))
        return 0
    if len(argv) != 3:
        print("usage: run_opcode_gpu_differ.py <differ binary> <work directory>\n"
              "       run_opcode_gpu_differ.py --stage3-samples <directory>")
        return 1
    differ, directory = Path(argv[1]), Path(argv[2])
    if not differ.is_file():
        print("FAIL: binary not found: %s (build target dng_opcode_gpu_differ)" % differ)
        return 1
    manifest_path, row_count, accepted_count = write_samples(directory)
    run = subprocess.run([str(differ), "run", str(manifest_path)], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, errors="replace")
    print(run.stdout)
    summary = [line for line in run.stdout.splitlines() if line.startswith("SUMMARY")]
    expected = "samples=%d parsed=%d" % (row_count, row_count)
    ok = (run.returncode == 0 and len(summary) == 1 and expected in summary[0]
          and "differ0=%d" % accepted_count in summary[0] and all(field in summary[0] for field in REQUIRED_SUMMARY_FIELDS))
    if not ok:
        print("FAIL: differ rc=%d, wanted SUMMARY with %s differ0=%d %s; got %s"
              % (run.returncode, expected, accepted_count, " ".join(REQUIRED_SUMMARY_FIELDS), summary))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
