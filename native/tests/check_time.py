"""Per-check time lines for the Python test drivers, in the one format
run_tests.py judges (the same line test_report.h prints from C++):

    [CHECK TIME] <Prefix> <name> seconds=<s>

`timed(prefix, name)` is a context manager, `timed_call(prefix)` a decorator
(name = function name + its str arguments), and the module itself is a pytest
plugin (`-p check_time`) that prints one line per test.
"""
import contextlib
import functools
import time


def format_line(prefix: str, name: str, seconds: float) -> str:
    return f"[CHECK TIME] {prefix} {name} seconds={seconds:.3f}"


def emit(prefix: str, name: str, seconds: float) -> None:
    print(format_line(prefix, name, seconds), flush=True)


@contextlib.contextmanager
def timed(prefix: str, name: str):
    started = time.monotonic()
    try:
        yield
    finally:
        emit(prefix, name, time.monotonic() - started)


def timed_call(prefix: str):
    def decorate(function):
        @functools.wraps(function)
        def wrapper(*args, **kwargs):
            strings = [value for value in (*args, *kwargs.values()) if isinstance(value, str)]
            with timed(prefix, " ".join([function.__name__, *strings])):
                return function(*args, **kwargs)
        return wrapper
    return decorate


def pytest_runtest_logreport(report):
    """pytest hook: setup + call + teardown of one test is one check."""
    if report.when == "teardown":
        emit("Pytest", report.nodeid, _durations.pop(report.nodeid, 0.0) + report.duration)
    else:
        _durations[report.nodeid] = _durations.get(report.nodeid, 0.0) + report.duration


_durations: dict = {}
