#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Create a 64 MB MBR FAT32 image for the host FAT32 tests.

    python3 tests/fat32/mkimage.py <image>
"""
import struct
import subprocess
import sys
from pathlib import Path

SIZE = 64 * 1024 * 1024
PART_LBA = 2048


def main(path: str):
    p = Path(path)
    p.write_bytes(b"\0" * SIZE)
    with p.open("r+b") as f:
        mbr = bytearray(512)
        mbr[446 + 4] = 0x0C                 # FAT32 LBA
        struct.pack_into("<I", mbr, 446 + 8, PART_LBA)
        struct.pack_into("<I", mbr, 446 + 12, SIZE // 512 - PART_LBA)
        mbr[510:512] = b"\x55\xaa"
        f.seek(0)
        f.write(mbr)
    subprocess.run(["mkfs.fat", "-F", "32", "--offset=%d" % PART_LBA,
                    str(p)], check=True, stdout=subprocess.DEVNULL)
    print(f"created {p} ({SIZE // (1024*1024)} MB, FAT32 at LBA {PART_LBA})")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <image>", file=sys.stderr)
        sys.exit(2)
    main(sys.argv[1])
