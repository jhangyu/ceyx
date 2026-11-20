"""Unit tests for native/scripts/codec_capability_probe.py.

Run: python3 -m pytest native/scripts/tests/test_codec_capability_probe.py -q
"""
import ctypes
import importlib.util
import json
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
PROBE_PATH = REPO_ROOT / "native" / "scripts" / "codec_capability_probe.py"

spec = importlib.util.spec_from_file_location("codec_capability_probe", PROBE_PATH)
ccp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ccp)


def run_cli(args):
    return subprocess.run(
        [sys.executable, str(PROBE_PATH)] + args,
        capture_output=True, text=True, stdin=subprocess.DEVNULL, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    )










def test_cli_missing_lib_exits_1():
    result = run_cli(["/nonexistent/lib.so", "--expect", "jxl:encode=1"])
    assert result.returncode == 1
    assert "dlopen failed" in result.stderr


def _find_local_lib():
    """Locate a locally built dng_decoder_native shared library, if any."""
    for pattern in ("libdng_decoder_native.dylib", "libdng_decoder_native.so",
                    "dng_decoder_native.dll"):
        matches = sorted(REPO_ROOT.glob(f"native/build*/{pattern}"))
        if matches:
            return matches[0]
    return None



def test_wrong_expectation_exits_1_on_real_library(tmp_path):
    lib = _find_local_lib()
    if lib is None:
        import pytest
        pytest.skip("no locally built dng_decoder_native library found")
    loaded = ctypes.CDLL(str(lib))
    loaded.ceyx_encode_supports.argtypes = [ctypes.c_int32]
    loaded.ceyx_encode_supports.restype = ctypes.c_int32
    actual = loaded.ceyx_encode_supports(ccp.FORMATS["jxl"])
    wrong = 0 if actual == 1 else 1
    result = run_cli([str(lib), "--expect", f"jxl:encode={wrong}"])
    assert result.returncode == 1
    assert "capability mismatch" in result.stderr



def test_json_out_written_on_capability_mismatch(tmp_path):
    lib = _find_local_lib()
    if lib is None:
        import pytest
        pytest.skip("no locally built dng_decoder_native library found")
    loaded = ctypes.CDLL(str(lib))
    loaded.ceyx_encode_supports.argtypes = [ctypes.c_int32]
    loaded.ceyx_encode_supports.restype = ctypes.c_int32
    actual = loaded.ceyx_encode_supports(ccp.FORMATS["jxl"])
    wrong = 0 if actual == 1 else 1
    out_path = tmp_path / "result.json"
    result = run_cli([str(lib), "--expect", f"jxl:encode={wrong}",
                       "--json-out", str(out_path)])
    assert result.returncode == 1
    assert out_path.exists()
    data = json.loads(out_path.read_text())
    assert data["ok"] is False
    assert data["results"][0]["expected"] == wrong


# --- WI-5: --expect-cap build-capability surface ---------------------------









def test_capability_mismatch_and_unverified_on_real_library(tmp_path):
    lib = _find_local_lib()
    if lib is None:
        import pytest
        pytest.skip("no locally built dng_decoder_native library found")
    loaded = ctypes.CDLL(str(lib))
    try:
        cap_fn = loaded.ceyx_build_capabilities
    except AttributeError:
        import pytest
        pytest.skip("local library predates WI-5's ceyx_build_capabilities export")
    cap_fn.argtypes = [ctypes.c_char_p]
    cap_fn.restype = ctypes.c_int32

    # Missing/unexpectedly-present: flip a real answer and expect MISMATCH.
    actual = cap_fn(b"ICC")
    wrong = 0 if actual == 1 else 1
    out_path = tmp_path / "result.json"
    result = run_cli([str(lib), "--expect-cap", f"ICC={wrong}", "--json-out", str(out_path)])
    assert result.returncode == 1
    assert "capability mismatch" in result.stderr
    data = json.loads(out_path.read_text())
    assert data["capability_results"][0]["ok"] is False

    # Unknown-capability-name: the library itself reports -1 for a name it
    # does not recognise (WI-5 plan step 5.3: an unrecognised-by-the-library
    # answer is UNVERIFIED, not "confirmed absent").
    unknown = cap_fn(b"NOTACAPABILITY")
    assert unknown == -1


