#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Create FAT32/FAT16/exFAT/GPT card-layout images for the mount test.

    python3 tests/fat32/mklayouts.py <outdir>

The images are 64 MiB each.  They cover the layouts a user card can have:
MBR type 0x0B/0x0C (FAT32), superfloppy (BPB at LBA 0), GPT (protective MBR
0xEE), exFAT in an MBR partition of type 0x07, and FAT16 (MBR type 0x0E).
The mount must accept the three FAT32 layouts and refuse the other three.
"""
import struct
import subprocess
import sys
from pathlib import Path

SIZE = 64 * 1024 * 1024
PART_LBA = 2048


def blank(p: Path):
    p.write_bytes(b"\0" * SIZE)


def mbr(p: Path, ptype: int):
    with p.open("r+b") as f:
        m = bytearray(512)
        m[446 + 4] = ptype
        struct.pack_into("<I", m, 446 + 8, PART_LBA)
        struct.pack_into("<I", m, 446 + 12, SIZE // 512 - PART_LBA)
        m[510:512] = b"\x55\xaa"
        f.seek(0)
        f.write(m)


def mkfs(p: Path, fat: int, offset: int):
    cmd = ["mkfs.fat", "-F", str(fat)]
    if offset:
        cmd.append("--offset=%d" % offset)
    cmd.append(str(p))
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def exfat(p: Path):
    """MBR type 0x07 with an exFAT volume at PART_LBA.

    mkfs.exfat has no offset option, so the volume is formatted in a
    partition-sized file and copied in after the MBR.
    """
    part = p.with_suffix(".part")
    try:
        part.write_bytes(b"\0" * (SIZE - PART_LBA * 512))
        subprocess.run(["mkfs.exfat", "-L", "PLAY", str(part)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        blank(p)
        mbr(p, 0x07)
        with p.open("r+b") as f:
            f.seek(PART_LBA * 512)
            f.write(part.read_bytes())
    finally:
        part.unlink(missing_ok=True)


def main(outdir: str):
    d = Path(outdir)
    d.mkdir(parents=True, exist_ok=True)

    for name, ptype in (("mbr0b.img", 0x0B), ("mbr0c.img", 0x0C)):
        p = d / name
        blank(p)
        mbr(p, ptype)
        mkfs(p, 32, PART_LBA)

    p = d / "super.img"
    blank(p)
    mkfs(p, 32, 0)

    p = d / "fat16.img"
    blank(p)
    mbr(p, 0x0E)
    mkfs(p, 16, PART_LBA)

    exfat(d / "exfat.img")

    p = d / "gpt.img"
    blank(p)
    subprocess.run(["sgdisk", "-a", "1", "-n", "1:%d:-1" % PART_LBA,
                    "-t", "1:0700", str(p)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    mkfs(p, 32, PART_LBA)

    print(f"created {len(list(d.glob('*.img')))} layout images in {d}")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <outdir>", file=sys.stderr)
        sys.exit(2)
    main(sys.argv[1])
