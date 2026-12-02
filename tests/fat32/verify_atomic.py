#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify the final PROJECT.DAT from test_atomic.c with the independent reader.

    python3 tests/fat32/verify_atomic.py <image>
"""
import sys
from pathlib import Path

from fat32_reader import Fat32


def main(path):
    fs = Fat32(Path(path))
    try:
        data = fs.read_file("PROJECT.DAT")
    finally:
        fs.close()
    if data != b"\x5a" * 4096:
        print(f"FAIL: PROJECT.DAT {len(data)} bytes, want 4096 x 0x5A")
        return 1
    print("verify: PASS (PROJECT.DAT 4096 bytes, independent reader)")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <image>", file=sys.stderr)
        sys.exit(2)
    raise SystemExit(main(sys.argv[1]))
