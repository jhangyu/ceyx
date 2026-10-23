"""Unit tests for native/scripts/deps/fetch.py (D3 round 1, A3.3).

Run with: python3 -m pytest native/scripts/deps/tests/test_fetch.py -v
(or python3 native/scripts/deps/tests/test_fetch.py to run standalone via unittest).
"""
from __future__ import annotations

import hashlib
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import fetch as fetch_module  # noqa: E402


def _sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class TestVerifySha256(unittest.TestCase):
    def test_matching_hash_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "good.bin"
            payload = b"the quick brown fox"
            path.write_bytes(payload)
            fetch_module.verify_sha256(path, _sha256_hex(payload))  # must not raise

    def test_mismatched_hash_raises_naming_file_and_both_hashes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "corrupt.bin"
            payload = b"not what you expected"
            path.write_bytes(payload)
            wrong_hash = _sha256_hex(b"something else entirely")
            with self.assertRaises(fetch_module.FetchError) as ctx:
                fetch_module.verify_sha256(path, wrong_hash)
            message = str(ctx.exception)
            self.assertIn(str(path), message)
            self.assertIn(wrong_hash, message)
            self.assertIn(_sha256_hex(payload), message)


if __name__ == "__main__":
    unittest.main()
