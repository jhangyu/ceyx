"""Tests for fetch_libjxl.py -- all runnable on macOS/Linux without network
or a real libjxl checkout.
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from deps import fetch_libjxl  # noqa: E402


class TestSkcms(unittest.TestCase):
    def test_skcms_is_on_not_off(self) -> None:
        """This flag must never be flipped OFF to make a build pass."""
        self.assertIn("-DJPEGXL_ENABLE_SKCMS=ON", fetch_libjxl._CMAKE_ARGS_BASE)


if __name__ == "__main__":
    unittest.main()
