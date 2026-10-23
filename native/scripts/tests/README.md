# native/scripts/tests

Unit tests for the CI scripts in `native/scripts/`. They run with every other
Python tooling test through `native/scripts/run_python_tests.py` (the local
prepush step `test-python`):

    python3 native/scripts/run_python_tests.py

This suite is deliberately NOT run in CI. CI is compile-only by user ruling
(2026-10-02); `native/scripts/ci/check_no_test_execution_in_ci.py` enforces
that, and its exemption list must not be widened to admit this suite.
