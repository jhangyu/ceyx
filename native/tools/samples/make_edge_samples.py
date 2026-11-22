#!/usr/bin/env python3
"""Write deterministic synthetic float (16/24/32-bit) and uint32 Stage-1 DNG edge-value samples.

Stdlib only. Each sample is a small uncompressed DNG (raw image in IFD0) with the colour tags a
full decode needs, plus at most one OpcodeList1 tag. Byte layouts follow the vendored Adobe DNG
SDK reader (native/third_party/dng_sdk/source). Float content is bit patterns in [+0, 1.0] plus
planted signed zeros, subnormals, values above 1.0, negatives, and (float32nan, float16 and
float24 bit patterns) NaN and Inf.

Usage: python3 make_edge_samples.py <output_directory>
Writes <base>__<kind>__<variant>.dng and rows.json (file, expected, note per row).
FixBadPixels rows are not written: the SDK refuses them on float and uint32 data.
"""
import json
import struct
import sys
from pathlib import Path

DNG_VERSION_1_3 = 0x01030000

OPCODE_IDS = {
    "WarpRectilinear": 1, "WarpFisheye": 2, "FixVignetteRadial": 3,
    "TrimBounds": 6, "MapTable": 7, "MapPolynomial": 8, "GainMap": 9, "DeltaPerRow": 10,
    "DeltaPerColumn": 11, "ScalePerRow": 12, "ScalePerColumn": 13,
}

TIFF_BYTE, TIFF_ASCII, TIFF_SHORT, TIFF_LONG, TIFF_RATIONAL, TIFF_UNDEFINED, TIFF_SRATIONAL = 1, 2, 3, 4, 5, 7, 10
PHOTOMETRIC_CFA = 32803
PHOTOMETRIC_LINEAR_RAW = 34892
ILLUMINANT_D65 = 21
RATIONAL_DENOMINATOR = 10000
# XYZ(D65) -> camera: the XYZ -> linear sRGB matrix, so the camera behaves like sRGB primaries.
COLOR_MATRIX_1 = (3.2406, -1.5372, -0.4986, -0.9689, 1.8758, 0.0415, 0.0557, -0.2040, 1.0570)
AS_SHOT_NEUTRAL = (0.5, 1.0, 0.7)
BAYER_RGGB = (0, 1, 1, 2)
RGB_COLORS = (0, 1, 2)  # CFAPlaneColor keys: 0 R, 1 G, 2 B, 3 C, 4 M, 5 Y
COLOR_MATRIX_1_FOUR_PLANES = COLOR_MATRIX_1 + (0.3, 0.4, 0.3)  # fourth matrix row
AS_SHOT_NEUTRAL_FOUR_PLANES = AS_SHOT_NEUTRAL + (0.8,)
# 6x6 X-Trans repeat (0 R, 1 G, 2 B): 20 G, 8 R, 8 B. Same table as native/tests/run_opcode_gpu_differ.py.
XTRANS_PATTERN = (1, 2, 1, 1, 0, 1,
                  0, 1, 0, 2, 1, 2,
                  1, 2, 1, 1, 0, 1,
                  1, 0, 1, 1, 2, 1,
                  2, 1, 2, 0, 1, 0,
                  1, 0, 1, 1, 2, 1)

# Float and 32-bit integer Stage-1 images. For float bases low/high are bit patterns: [+0, 1.0], so the
# seeded content is log-spread and includes subnormals. `specials` are planted at fixed positions.
BASES = {
    "float16linear": dict(image_class="linear_raw_3plane_float16", width=46, height=34, planes=3, bits=16,
                          sample_format="float", cfa=None, active_area=None,
                          black=0, white=1, low=0, high=0x3C00, seed=0x0F16,
                          specials=(0x0000, 0x8000, 0x0001, 0x03FF, 0x0400, 0x3BFF, 0x3C00, 0x3C01,
                                    0x3E00, 0x4400, 0x7BFF, 0xB400,
                                    0x7C00, 0xFC00, 0x7E00, 0x7C01, 0xFE00)),  # +Inf -Inf NaN sNaN -NaN
    "float24bayer": dict(image_class="bayer_float24", width=70, height=52, planes=1, bits=24,
                         sample_format="float", cfa=(2, 2, BAYER_RGGB), active_area=(2, 2, 50, 68),
                         black=0, white=1, low=0, high=0x3F0000, seed=0x0F24,
                         specials=(0x000000, 0x800000, 0x000001, 0x00FFFF, 0x010000, 0x3EFFFF, 0x3F0000,
                                   0x3F0001, 0x3F8000, 0x410000, 0x7EFFFF, 0xBD0000,
                                   0x7F0000, 0xFF0000, 0x7F8000, 0x7F0001)),  # +Inf -Inf NaN sNaN
    "float32bayer": dict(image_class="bayer_float32", width=70, height=52, planes=1, bits=32,
                         sample_format="float", cfa=(2, 2, BAYER_RGGB), active_area=(2, 2, 50, 68),
                         black=0, white=1, low=0, high=0x3F800000, seed=0x0F32,
                         specials=(0x00000000, 0x80000000, 0x00000001, 0x007FFFFF, 0x00800000,
                                   0x3F7FFFFF, 0x3F800000, 0x3F800001, 0x3FC00000, 0x40800000,
                                   0x7149F2CA, 0xBE800000, 0x80000001)),
    # Same as float32bayer plus NaN and Inf: the 32-bit float reader passes them through unchanged.
    "float32nan": dict(image_class="bayer_float32_nan_inf", width=70, height=52, planes=1, bits=32,
                       sample_format="float", cfa=(2, 2, BAYER_RGGB), active_area=(2, 2, 50, 68),
                       black=0, white=1, low=0, high=0x3F800000, seed=0x0F33,
                       specials=(0x00000000, 0x80000000, 0x00000001, 0x3F800001, 0x7F7FFFFF,
                                 0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0xFFC00000, 0x7FC12345)),
    "uint32bayer": dict(image_class="bayer_uint32", width=70, height=52, planes=1, bits=32,
                        cfa=(2, 2, BAYER_RGGB), active_area=(2, 2, 50, 68),
                        black=0, white=0xFFFFFFFF, low=0, high=0xFFFFFFFF, seed=0x0E32,
                        specials=(0x00000000, 0x00000001, 0x0000FFFF, 0x00010000, 0x0001FFFF,
                                  0x7FFFFFFF, 0x80000000, 0xFFFFFFFF)),
}
# Same content as uint32bayer plus the value 2^24+1, the first integer a float32 cannot represent.
# float32 6x6 X-Trans and 2x2 CYGM (CFAPlaneColor [C, Y, G, M], pattern C Y / G M) carrying the edge values
# NaN (quiet, signalling, payload), +Inf, -Inf, subnormals and signed zero; no opcode list, Stage 3 rows.
CFA_EDGE_SPECIALS = (0x00000000, 0x80000000, 0x00000001, 0x007FFFFF, 0x00800000, 0x3F7FFFFF, 0x3F800000,
                     0x3F800001, 0x7F7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0xFFC00000,
                     0x7FC12345, 0x80000001)
BASES["float32cfa6"] = dict(image_class="xtrans_float32_nan_inf", width=100, height=82, planes=1, bits=32,
                            sample_format="float", cfa=(6, 6, XTRANS_PATTERN), colors=RGB_COLORS,
                            active_area=(3, 5, 79, 97), black=0, white=1, low=0, high=0x3F800000, seed=0x0F36,
                            specials=CFA_EDGE_SPECIALS)
BASES["float32cfa4"] = dict(image_class="cygm_float32_nan_inf", width=90, height=70, planes=1, bits=32,
                            sample_format="float", cfa=(2, 2, (3, 5, 1, 4)), colors=(3, 5, 1, 4),
                            active_area=(3, 1, 67, 85), black=0, white=1, low=0, high=0x3F800000, seed=0x0F34,
                            specials=CFA_EDGE_SPECIALS)
BASES["uint32bayer2p24p1"] = dict(BASES["uint32bayer"], specials=BASES["uint32bayer"]["specials"] + (0x01000001,))
OPCODE_LIST_TAGS = {1: 51008, 2: 51009}  # list 0 = no opcode list (Stage-2 linearization rows)
SAMPLE_FORMAT_FLOAT = 3
TIFF_TAG_SAMPLE_FORMAT = 339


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


def plant_specials(base, values):
    """Put base["specials"] (raw sample bit patterns) at fixed, distinct interior positions."""
    width, height, planes = base["width"], base["height"], base["planes"]
    positions = set()
    for index, value in enumerate(base.get("specials", ())):
        position = (3 + (index * 7) % (height - 6), 3 + (index * 11) % (width - 6), index % planes)
        assert position not in positions, position
        positions.add(position)
        values[(position[0] * width + position[1]) * planes + position[2]] = value
    return values


def is_float(base):
    return base.get("sample_format") == "float"


def pack_pixels(base, samples):
    bits = base["bits"]
    if bits == 16:
        return struct.pack("<%dH" % len(samples), *samples)
    if bits == 24:  # dng_read_image::ReadUncompressed reads a little-endian FP24 low byte first
        return b"".join(struct.pack("<I", value)[:3] for value in samples)
    if bits == 32:
        return struct.pack("<%dI" % len(samples), *samples)
    return bytes(samples)


def area_spec(top, left, bottom, right, plane=0, planes=1, row_pitch=1, column_pitch=1):
    return dict(area=[top, left, bottom, right], plane=plane, planes=planes,
                row_pitch=row_pitch, column_pitch=column_pitch)


def pack_area(spec):
    top, left, bottom, right = spec["area"]
    height, width = bottom - top, right - left
    # dng_area_spec::GetData clamps a pitch >= the extent, which would change the re-spool.
    assert spec["row_pitch"] < max(height, 2) and spec["column_pitch"] < max(width, 2), spec
    return struct.pack(">iiiiIIII", top, left, bottom, right, spec["plane"], spec["planes"],
                       spec["row_pitch"], spec["column_pitch"])


def divide_up(numerator, denominator):
    return (numerator + denominator - 1) // denominator


def opcode(kind, payload, params, changes_on_reapply, opcode_id=None,
           min_version=DNG_VERSION_1_3, flags=0):
    return dict(kind=kind, id=opcode_id if opcode_id is not None else OPCODE_IDS[kind],
                min_version=min_version, flags=flags, params=params,
                changes_on_reapply=changes_on_reapply, payload=payload)


def trim_bounds(top, left, bottom, right):
    return opcode("TrimBounds", struct.pack(">iiii", top, left, bottom, right),
                  dict(bounds=[top, left, bottom, right]), False)


def map_table(spec, table, rule, min_version=DNG_VERSION_1_3, flags=0):
    payload = pack_area(spec) + struct.pack(">I", len(table)) + struct.pack(">%dH" % len(table), *table)
    return opcode("MapTable", payload, dict(spec, count=len(table), rule=rule), True,
                  min_version=min_version, flags=flags)


def map_polynomial(spec, coefficients):
    payload = pack_area(spec) + struct.pack(">I", len(coefficients) - 1)
    payload += struct.pack(">%dd" % len(coefficients), *coefficients)
    return opcode("MapPolynomial", payload,
                  dict(spec, degree=len(coefficients) - 1, coefficients=list(coefficients)), True)


def per_line_table(kind, spec, values):
    top, left, bottom, right = spec["area"]
    if kind in ("DeltaPerRow", "ScalePerRow"):
        expected_count = divide_up(bottom - top, spec["row_pitch"])
    else:
        expected_count = divide_up(right - left, spec["column_pitch"])
    assert len(values) == expected_count, (kind, len(values), expected_count)
    values = [struct.unpack(">f", struct.pack(">f", v))[0] for v in values]  # real32 exact
    payload = pack_area(spec) + struct.pack(">I", len(values)) + struct.pack(">%df" % len(values), *values)
    return opcode(kind, payload, dict(spec, count=len(values), values=values), True)


def gain_map(spec, points_vertical, points_horizontal, spacing, origin, map_planes, gains):
    spacing_vertical, spacing_horizontal = spacing
    origin_vertical, origin_horizontal = origin
    # dng_gain_map::GetStream forces spacing 1 / origin 0 on a 1-point axis; write that so the re-spool matches.
    if points_vertical == 1:
        spacing_vertical, origin_vertical = 1.0, 0.0
    if points_horizontal == 1:
        spacing_horizontal, origin_horizontal = 1.0, 0.0
    assert len(gains) == points_vertical * points_horizontal * map_planes
    gains = [struct.unpack(">f", struct.pack(">f", g))[0] for g in gains]
    payload = pack_area(spec) + struct.pack(">II", points_vertical, points_horizontal)
    payload += struct.pack(">dddd", spacing_vertical, spacing_horizontal, origin_vertical, origin_horizontal)
    payload += struct.pack(">I", map_planes) + struct.pack(">%df" % len(gains), *gains)
    return opcode("GainMap", payload,
                  dict(spec, points=[points_vertical, points_horizontal],
                       spacing=[spacing_vertical, spacing_horizontal],
                       origin=[origin_vertical, origin_horizontal], map_planes=map_planes, gains=gains),
                  True)


def warp_rectilinear(plane_parameters, center_horizontal, center_vertical):
    payload = struct.pack(">I", len(plane_parameters))
    for parameters in plane_parameters:
        assert len(parameters) == 6  # kr0..kr3, kt0, kt1
        payload += struct.pack(">6d", *parameters)
    payload += struct.pack(">dd", center_horizontal, center_vertical)
    return opcode("WarpRectilinear", payload,
                  dict(planes=len(plane_parameters), coefficients=[list(p) for p in plane_parameters],
                       center=[center_horizontal, center_vertical]), True)


def warp_fisheye(plane_parameters, center_horizontal, center_vertical):
    payload = struct.pack(">I", len(plane_parameters))
    for parameters in plane_parameters:
        assert len(parameters) == 4  # kr0..kr3
        payload += struct.pack(">4d", *parameters)
    payload += struct.pack(">dd", center_horizontal, center_vertical)
    return opcode("WarpFisheye", payload,
                  dict(planes=len(plane_parameters), coefficients=[list(p) for p in plane_parameters],
                       center=[center_horizontal, center_vertical]), True)


def fix_vignette_radial(terms, center_horizontal, center_vertical):
    assert len(terms) == 5  # dng_vignette_radial_params::kNumTerms
    payload = struct.pack(">5d", *terms) + struct.pack(">dd", center_horizontal, center_vertical)
    is_nop = all(term == 0.0 for term in terms)
    return opcode("FixVignetteRadial", payload,
                  dict(terms=list(terms), center=[center_horizontal, center_vertical], is_nop=is_nop),
                  not is_nop)


def opcode_list_bytes(opcodes):
    blob = struct.pack(">I", len(opcodes))
    for entry in opcodes:
        blob += struct.pack(">IIII", entry["id"], entry["min_version"], entry["flags"], len(entry["payload"]))
        blob += entry["payload"]
    return blob


def full_area(base, plane=0, planes=None):
    return area_spec(0, 0, base["height"], base["width"], plane,
                     planes if planes is not None else base["planes"])


def shift_table(base):
    return [index + 1 for index in range(4096)]  # x -> x+1 below the top entry, last entry replicated above


def row(base_name, kind_label, variant, opcodes, expected="ok", planted=None, crop=None,
        active_area="base", note="", list_number=1, linearization=None, error_code=None):
    """linearization = None or (summary dict, black tag, white tag, extra tags) from linearization_tags()."""
    return dict(base=base_name, kind_label=kind_label, variant=variant, opcodes=opcodes,
                expected=expected, planted=planted, crop=crop, active_area=active_area, note=note,
                list_number=list_number, linearization=linearization, error_code=error_code)


SDK_RULE_LONG_TO_FLOAT = ("SDK has no ttLong->ttFloat buffer conversion: ThrowNotYetImplemented "
                          "(dng_pixel_buffer.cpp:1136-1190)")
SDK_RULE_MAP_TABLE = "ttShort buffer (dng_misc_opcodes.cpp:389): ttFloat rounds to 16 bits, ttLong keeps the low 16 bits"


def catalogue_float_and_long():
    """Every OpcodeList1 kind on 16/24/32-bit float and 32-bit unsigned Stage-1 images."""
    rows = []
    for name in ("float16linear", "float24bayer", "float32bayer", "uint32bayer"):
        base = BASES[name]
        height, width, planes = base["height"], base["width"], base["planes"]
        float_buffer = dict(expected="expected_error", note=SDK_RULE_LONG_TO_FLOAT) if not is_float(base) else {}
        area = full_area(base)
        trim = (2, 2, height - 2, width - 2)
        rows.append(row(name, "TrimBounds", "interior", [trim_bounds(*trim)],
                        crop=(2, 2, trim[3] - trim[1] - 8, trim[2] - trim[0] - 8)))
        rows.append(row(name, "MapTable", "shift_plus_one", [map_table(area, shift_table(base), "x->x+1 (x<4096)")],
                        note=SDK_RULE_MAP_TABLE))
        rows.append(row(name, "MapPolynomial", "degree1", [map_polynomial(area, (0.001, 1.5))], **float_buffer))
        rows.append(row(name, "GainMap", "map_2x3_covering",
                        [gain_map(area, 2, 3, (1.0, 0.5), (0.0, 0.0), 1, [1.0, 1.2, 0.9, 0.8, 1.1, 1.3])],
                        **float_buffer))
        rows.append(row(name, "DeltaPerRow", "small_positive_deltas",
                        [per_line_table("DeltaPerRow", area, [0.01 * (1 + index % 5) for index in range(height)])],
                        **float_buffer))
        rows.append(row(name, "DeltaPerColumn", "small_mixed_sign_deltas",
                        [per_line_table("DeltaPerColumn", area, [(index % 9) * 0.01 - 0.04 for index in range(width)])],
                        **float_buffer))
        rows.append(row(name, "ScalePerRow", "scale_above_one",
                        [per_line_table("ScalePerRow", area, [1.1 + 0.01 * index for index in range(height)])],
                        **float_buffer))
        rows.append(row(name, "ScalePerColumn", "scale_not_one",
                        [per_line_table("ScalePerColumn", area, [0.8] * width)], **float_buffer))
        rows.append(row(name, "FixVignetteRadial", "centre_middle",
                        [fix_vignette_radial((0.3, -0.1, 0.05, 0.0, 0.0), 0.5, 0.5)], **float_buffer))
        rectilinear = [(1.0, -0.02, 0.005, 0.0, 0.0005, -0.0003), (1.0, -0.021, 0.0052, 0.0, 0.0005, -0.0003),
                       (1.0, -0.019, 0.0048, 0.0, 0.0005, -0.0003)][:planes]
        fisheye = [(1.0, -0.05, 0.01, 0.0), (1.0, -0.052, 0.011, 0.0), (1.0, -0.048, 0.009, 0.0)][:planes]
        rows.append(row(name, "WarpRectilinear", "params_%dplane" % planes,
                        [warp_rectilinear(rectilinear, 0.45, 0.55)], **float_buffer))
        rows.append(row(name, "WarpFisheye", "params_%dplane" % planes, [warp_fisheye(fisheye, 0.5, 0.5)],
                        expected=float_buffer.get("expected", "ok"),
                        note=float_buffer.get("note", "no GPU path today (P/dng_warp_halide.cpp:814-817)")))
    # NaN / Inf survive the 32-bit float reader: kinds that copy, quantize, pin and interpolate them.
    base = BASES["float32nan"]
    area = full_area(base)
    trim = (2, 2, base["height"] - 2, base["width"] - 2)
    nan_note = "NaN/Inf in the Stage-1 image"
    rows.append(row("float32nan", "TrimBounds", "interior", [trim_bounds(*trim)],
                    crop=(2, 2, trim[3] - trim[1] - 8, trim[2] - trim[0] - 8), note=nan_note))
    rows.append(row("float32nan", "MapTable", "shift_plus_one", [map_table(area, shift_table(base), "x->x+1 (x<4096)")],
                    note=nan_note))
    rows.append(row("float32nan", "MapPolynomial", "degree1", [map_polynomial(area, (0.001, 1.5))], note=nan_note))
    rows.append(row("float32nan", "ScalePerColumn", "scale_not_one",
                    [per_line_table("ScalePerColumn", area, [0.8] * base["width"])], note=nan_note))
    rows.append(row("float32nan", "WarpRectilinear", "params_1plane",
                    [warp_rectilinear([(1.0, -0.02, 0.005, 0.0, 0.0005, -0.0003)], 0.5, 0.5)], note=nan_note))
    return rows


def catalogue_cfa_edge():
    """Stage 3 rows without an opcode list: the CFA edge-value bases."""
    note = "NaN/Inf/subnormal in the Stage-1 image, Stage 3 only"
    return [row(name, "CfaEdge", "stage3", [], list_number=0, note=note) for name in ("float32cfa6", "float32cfa4")]


def linearization_tags(table=None, table_rule=None, repeat=None, black=None, black_type=TIFF_LONG,
                       delta_h=None, delta_v=None, white=None):
    """Raw-IFD linearization tags (dng_ifd.cpp:1472-1720) -> (summary, black tag, white tag, extra tags)."""
    extra = []
    summary = {}
    if table is not None:
        assert 2 <= len(table) <= 65536  # dng_ifd.cpp IsValidDNG LinearizationTable count
        extra.append((50712, TIFF_SHORT, list(table)))
        summary.update(table_count=len(table), table_rule=table_rule)
    if repeat is not None:
        extra.append((50713, TIFF_SHORT, list(repeat)))
        summary["black_repeat"] = list(repeat)
    if delta_h is not None:
        extra.append((50715, TIFF_SRATIONAL, rational_pairs(delta_h)))
        summary["black_delta_h"] = list(delta_h[:3]) + ["..."] + list(delta_h[-1:])
    if delta_v is not None:
        extra.append((50716, TIFF_SRATIONAL, rational_pairs(delta_v)))
        summary["black_delta_v"] = list(delta_v[:3]) + ["..."] + list(delta_v[-1:])
    black_tag = None
    if black is not None:
        values = rational_pairs(black) if black_type == TIFF_RATIONAL else list(black)
        black_tag = (50714, black_type, values)
        summary["black"] = list(black)
    white_tag = (50717, TIFF_LONG, list(white)) if white is not None else None
    if white is not None:
        summary["white"] = list(white)
    return summary, black_tag, white_tag, extra


def stage2_row(base_name, variant, note="", active_area="base", crop=None, expected="ok", error_code=None, **tags):
    return row(base_name, "Linearization", variant, [], note=note, active_area=active_area, crop=crop,
               list_number=0, linearization=linearization_tags(**tags), expected=expected, error_code=error_code)


def catalogue_stage2():
    """After-linearization (Stage-2) rows: no opcode list; the linearization tags are the subject.
    LinearizationTable is only valid for integer data of at most 16 bits (dng_ifd.cpp:3563-3570)."""
    rows = []
    # Float and 32-bit integer: black/white/ActiveArea/crop only (no LinearizationTable allowed).
    rows += [
        stage2_row("float32bayer", "black_rational_per_cfa_phase", repeat=(2, 2), black=[0.01, 0.02, 0.015, 0.0125],
                   black_type=TIFF_RATIONAL),
        stage2_row("float32bayer", "black_with_delta_h_v", black=[0.01], black_type=TIFF_RATIONAL,
                   delta_h=[((index % 7) - 3) * 0.0005 for index in range(66)],
                   delta_v=[((index % 5) - 2) * 0.001 for index in range(48)]),
        stage2_row("float32bayer", "white_level_above_one", white=[2]),
        stage2_row("float32bayer", "active_area_odd_offset", active_area=(1, 1, 51, 69)),
        stage2_row("float32bayer", "default_crop_fractional_rational", crop=(0.5, 1.5, 60.5, 40.25)),
        stage2_row("float32nan", "black_rational", black=[0.01], black_type=TIFF_RATIONAL,
                   note="NaN/Inf in the Stage-1 image"),
        stage2_row("float24bayer", "black_rational_per_cfa_phase", repeat=(2, 2), black=[0.01, 0.02, 0.015, 0.0125],
                   black_type=TIFF_RATIONAL),
        stage2_row("float24bayer", "active_area_odd_offset", active_area=(1, 1, 51, 69)),
        stage2_row("float16linear", "white_level_per_sample", white=[1, 2, 4]),
        stage2_row("float16linear", "black_rational_per_sample", black=[0.01, 0.02, 0.03], black_type=TIFF_RATIONAL),
        stage2_row("float16linear", "black_delta_h_v", black=[0.01, 0.01, 0.01], black_type=TIFF_RATIONAL,
                   delta_h=[((index % 7) - 3) * 0.0005 for index in range(46)],
                   delta_v=[((index % 5) - 2) * 0.001 for index in range(34)]),
        stage2_row("uint32bayer", "black_repeat_2x2_with_delta_h_v", repeat=(2, 2),
                   black=[1000000, 2000000, 1500000, 3000000],
                   delta_h=[((index % 7) - 3) * 1000.25 for index in range(66)],
                   delta_v=[((index % 5) - 2) * 2000.5 for index in range(48)]),
        stage2_row("uint32bayer", "white_level_below_max", white=[0xF0000000]),
        stage2_row("uint32bayer", "active_area_odd_offset", active_area=(1, 1, 51, 69)),
        stage2_row("uint32bayer2p24p1", "u32_2p24p1", repeat=(2, 2),
                   black=[1000000, 2000000, 1500000, 3000000],
                   delta_h=[((index % 7) - 3) * 1000.25 for index in range(66)],
                   delta_v=[((index % 5) - 2) * 2000.5 for index in range(48)],
                   note="source contains 16777217 (2^24+1); same tags as uint32bayer black_repeat_2x2_with_delta_h_v"),
    ]
    return rows


def rational_pairs(values):
    pairs = []
    for value in values:
        pairs.extend((int(round(value * RATIONAL_DENOMINATOR)), RATIONAL_DENOMINATOR))
    return pairs


def encode_tag_values(tag_type, values):
    if tag_type in (TIFF_BYTE, TIFF_UNDEFINED, TIFF_ASCII):
        return bytes(values)
    code = {TIFF_SHORT: "H", TIFF_LONG: "I", TIFF_RATIONAL: "I", TIFF_SRATIONAL: "i"}[tag_type]
    return struct.pack("<%d%s" % (len(values), code), *values)


def tag_count(tag_type, values):
    return len(values) // 2 if tag_type in (TIFF_RATIONAL, TIFF_SRATIONAL) else len(values)


def build_dng(base, samples, opcode_blob, active_area, crop, list_number=1, linearization=None):
    width, height, planes, bits = base["width"], base["height"], base["planes"], base["bits"]
    pixel_bytes = pack_pixels(base, samples)
    colors = base.get("colors", RGB_COLORS)
    four = len(colors) == 4 if base["cfa"] else planes == 4
    _, black_tag, white_tag, extra_tags = linearization if linearization else (None, None, None, [])
    tags = [
        (254, TIFF_LONG, [0]),
        (256, TIFF_LONG, [width]),
        (257, TIFF_LONG, [height]),
        (258, TIFF_SHORT, [bits] * planes),
        (259, TIFF_SHORT, [1]),
        (262, TIFF_SHORT, [PHOTOMETRIC_CFA if base["cfa"] else PHOTOMETRIC_LINEAR_RAW]),
        (273, TIFF_LONG, [0]),  # strip offset, patched below
        (274, TIFF_SHORT, [1]),
        (277, TIFF_SHORT, [planes]),
        (278, TIFF_LONG, [height]),
        (279, TIFF_LONG, [len(pixel_bytes)]),
        (284, TIFF_SHORT, [1]),
        (50706, TIFF_BYTE, [1, 4, 0, 0]),
        (50707, TIFF_BYTE, [1, 3, 0, 0]),
        (50708, TIFF_ASCII, list(b"Ceyx Synthetic OpcodeList1\0")),
        black_tag or (50714, TIFF_LONG, [base["black"]] * planes),
        white_tag or (50717, TIFF_LONG, [base["white"]] * planes),
        (50721, TIFF_SRATIONAL, rational_pairs(COLOR_MATRIX_1_FOUR_PLANES if four else COLOR_MATRIX_1)),
        (50728, TIFF_RATIONAL, rational_pairs(AS_SHOT_NEUTRAL_FOUR_PLANES if four else AS_SHOT_NEUTRAL)),
        (50778, TIFF_SHORT, [ILLUMINANT_D65]),
    ] + list(extra_tags)
    if opcode_blob is not None:
        tags.append((OPCODE_LIST_TAGS[list_number], TIFF_UNDEFINED, list(opcode_blob)))
    if is_float(base):
        tags.append((TIFF_TAG_SAMPLE_FORMAT, TIFF_SHORT, [SAMPLE_FORMAT_FLOAT] * planes))
    if base["cfa"]:
        rows, columns, pattern = base["cfa"]
        tags += [(33421, TIFF_SHORT, [rows, columns]), (33422, TIFF_BYTE, list(pattern)),
                 (50710, TIFF_BYTE, list(colors)), (50711, TIFF_SHORT, [1])]
    if active_area:
        tags.append((50829, TIFF_LONG, list(active_area)))
    if crop and all(isinstance(value, int) for value in crop):
        tags += [(50719, TIFF_LONG, [crop[0], crop[1]]), (50720, TIFF_LONG, [crop[2], crop[3]])]
    elif crop:
        tags += [(50719, TIFF_RATIONAL, rational_pairs(crop[:2])), (50720, TIFF_RATIONAL, rational_pairs(crop[2:]))]
    tags.sort(key=lambda entry: entry[0])
    assert len({entry[0] for entry in tags}) == len(tags), "duplicate tag"

    ifd_offset = 8
    data_offset = ifd_offset + 2 + 12 * len(tags) + 4
    encoded = [(tag, tag_type, tag_count(tag_type, values), encode_tag_values(tag_type, values))
               for tag, tag_type, values in tags]
    out_of_line = bytearray()
    entries = []
    for tag, tag_type, count, value_bytes in encoded:
        if len(value_bytes) <= 4:
            entries.append((tag, tag_type, count, value_bytes.ljust(4, b"\0"), None))
        else:
            entries.append((tag, tag_type, count, None, len(out_of_line)))
            out_of_line += value_bytes
            out_of_line += b"\0" * (-len(out_of_line) % 4)
    strip_offset = data_offset + len(out_of_line)
    ifd = bytearray(struct.pack("<H", len(entries)))
    for tag, tag_type, count, inline, relative in entries:
        if tag == 273:
            inline = struct.pack("<I", strip_offset)
        value_field = inline if inline is not None else struct.pack("<I", data_offset + relative)
        ifd += struct.pack("<HHI", tag, tag_type, count) + value_field
    ifd += struct.pack("<I", 0)
    return b"II*\0" + struct.pack("<I", ifd_offset) + bytes(ifd) + bytes(out_of_line) + pixel_bytes, pixel_bytes


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: make_edge_samples.py <output_directory>")
    output_directory = Path(sys.argv[1])
    output_directory.mkdir(parents=True, exist_ok=True)
    pristine = {name: plant_specials(base, base_samples(base)) for name, base in BASES.items()}
    rows_written = []
    for entry in catalogue_float_and_long() + catalogue_stage2() + catalogue_cfa_edge():
        base = BASES[entry["base"]]
        active_area = base["active_area"] if entry["active_area"] == "base" else entry["active_area"]
        blob = opcode_list_bytes(entry["opcodes"]) if entry["list_number"] else None
        dng_bytes, _ = build_dng(base, list(pristine[entry["base"]]), blob, active_area, entry["crop"],
                                 entry["list_number"], entry["linearization"])
        name = "%s__%s__%s.dng" % (entry["base"], entry["kind_label"].replace("+", "-"), entry["variant"])
        assert all(written["file"] != name for written in rows_written), name
        (output_directory / name).write_bytes(dng_bytes)
        rows_written.append(dict(file=name, expected=entry["expected"], note=entry["note"]))
    (output_directory / "rows.json").write_text(json.dumps(rows_written, indent=1, sort_keys=True) + "\n")
    print("samples=%d" % len(rows_written))


if __name__ == "__main__":
    main()
