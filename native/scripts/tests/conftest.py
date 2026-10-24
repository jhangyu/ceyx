"""Shared setup for the tooling tests: the Dart-source scan of
gen_export_manifest is read-only input that no test changes, so it runs once
per session instead of once per test (each scan re-reads every native source
file once per looked-up symbol)."""
import copy
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import gen_export_manifest  # noqa: E402

_scan_once = gen_export_manifest.scan
_scan_result = None


def _scan_shared():
    global _scan_result
    if _scan_result is None:
        _scan_result = _scan_once()
    return copy.deepcopy(_scan_result)


gen_export_manifest.scan = _scan_shared
