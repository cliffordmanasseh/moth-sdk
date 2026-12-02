#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify the file test_fat32.c wrote, with the independent reader.

    python3 tests/fat32/verify.py <image>
"""
import sys
from pathlib import Path

from fat32_reader import Fat32


def pattern(n):
    return bytes((i * 31 + (i >> 8) * 7 + (i >> 16)) & 0xFF
                 for i in range(n))


def main(path):
    fs = Fat32(Path(path))
    try:
        data = fs.read_file("TEST2.BIN")
    finally:
        fs.close()
    want = pattern(256 * 1024)
    if data != want:
        print(f"FAIL: TEST2.BIN {len(data)} bytes, expected {len(want)}")
        return 1
    print(f"verify: PASS (TEST2.BIN {len(data)} bytes, independent reader)")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <image>", file=sys.stderr)
        sys.exit(2)
    raise SystemExit(main(sys.argv[1]))
