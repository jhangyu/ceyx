#!/usr/bin/env python3
"""Every Python unit test of the build/CI tooling, in one process.

One setup group, `python-tooling`: the interpreter plus native/scripts on
sys.path -- no library, GPU, sample or container. Sections, each with its own
RC line:
  ci-selftest   unittest discovery of native/scripts/ci/tests (the same call
                as `ci.py selftest`, imported, not copied -- CI runs that
                command, so these tests must stay unittest.TestCase classes)
  pytest        native/scripts/tests + native/scripts/deps/tests
  test-manifest native/tests/check_test_manifest.py (every CMake test
                executable is listed in native/tests/gates.py)

Exit: 0 when every section passed, else 1.
Run: python3 native/scripts/run_python_tests.py
"""
import sys
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
REPO = SCRIPTS.parents[1]


def _ci_selftest() -> int:
    import importlib.util
    # ci.py shares its name with the ci/ package the suite imports, so it loads under another name.
    spec = importlib.util.spec_from_file_location("ci_entry", SCRIPTS / "ci.py")
    entry = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(entry)
    return entry._selftest()


def _pytest() -> int:
    import pytest
    sys.path.insert(0, str(REPO / "native" / "tests"))
    return int(pytest.main([str(SCRIPTS / "tests"), str(SCRIPTS / "deps" / "tests"), "-q", "-p", "no:cacheprovider",
                            "-p", "check_time"]))


def _test_manifest() -> int:
    sys.path.insert(0, str(REPO / "native" / "tests"))
    import check_test_manifest
    saved, sys.argv = sys.argv, ["check_test_manifest.py"]
    try:
        return check_test_manifest.main()
    finally:
        sys.argv = saved


SECTIONS = (("ci-selftest", _ci_selftest), ("pytest", _pytest), ("test-manifest", _test_manifest))


def main() -> int:
    sys.path.insert(0, str(SCRIPTS))
    print(f"PYTHON_TESTS_SETUP group=python-tooling python={sys.version.split()[0]} root={REPO}", flush=True)
    failed = 0
    for name, run in SECTIONS:
        # Each suite puts its own directories on sys.path (ci/ and deps/ both
        # hold a `run` module), so a section starts from the import state
        # the previous one found.
        saved_path, saved_modules = list(sys.path), set(sys.modules)
        try:
            rc = run()
        finally:
            sys.path[:] = saved_path
            for module in set(sys.modules) - saved_modules:
                del sys.modules[module]
        print(f"PYTHON_TESTS_RC section={name} rc={rc}", flush=True)
        failed += rc != 0
    print(f"PYTHON_TESTS_SUMMARY sections={len(SECTIONS)} failed={failed}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
