#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate the generated EVE custom-font blocks and kanji atlas.

    tools/eve_font_check.py

The font block uses the EVE 148-byte layout (format 2 = L4); the kanji atlas
is one row of 13 128x128 L8 cells.  This is a host check of the conversion.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FONTS = [
    ("archivo28.eve", 0x00050000, 28),
    ("archivo18.eve", 0x0005B000, 18),
    ("space16.eve", 0x00060000, 16),
    ("space12.eve", 0x00064000, 12),
    ("space10.eve", 0x00068000, 10),
]
DIGITS = [
    ("archivo48_digits.eve", 0x000A4000, 48),
]
KANJI = "遊拍型曲弾線時電音操格系双"
CELL = 128
HEADER = 0x94


def check_font(path: Path, base: int, size: int) -> list[str]:
    errs = []
    data = path.read_bytes()
    if len(data) < HEADER:
        return [f"{path.name}: short block"]
    widths = data[:128]
    fmt, stride, fw, fh = struct.unpack_from("<4I", data, 0x80)
    ptr, = struct.unpack_from("<I", data, 0x90)
    if fmt != 2:
        errs.append(f"{path.name}: format {fmt}, want 2 (L4)")
    if stride != (fw + 1) // 2:
        errs.append(f"{path.name}: stride {stride}, want {(fw + 1) // 2}")
    if ptr != base + HEADER:
        errs.append(f"{path.name}: glyph ptr 0x{ptr:06X}, want 0x{base + HEADER:06X}")
    want = HEADER + 95 * stride * fh
    if len(data) != want:
        errs.append(f"{path.name}: size {len(data)}, want {want}")
    if fh < size - 4 or fh > size + 12:
        errs.append(f"{path.name}: cell height {fh} not near {size}")
    for c in range(32, 127):
        if widths[c] == 0:
            errs.append(f"{path.name}: width {c} is zero")
            break
    # The glyph data for 'A' (65) and 'g' (103) must have ink.
    for c in (65, 103):
        off = HEADER + (c - 32) * stride * fh
        if not any(data[off:off + stride * fh]):
            errs.append(f"{path.name}: glyph {chr(c)!r} has no ink")
    return errs


def check_digits(path: Path, base: int, size: int) -> list[str]:
    errs = []
    data = path.read_bytes()
    if len(data) < HEADER:
        return [f"{path.name}: short block"]
    widths = data[:128]
    fmt, stride, fw, fh = struct.unpack_from("<4I", data, 0x80)
    ptr, = struct.unpack_from("<I", data, 0x90)
    if fmt != 2:
        errs.append(f"{path.name}: format {fmt}, want 2 (L4)")
    if stride != (fw + 1) // 2:
        errs.append(f"{path.name}: stride {stride}, want {(fw + 1) // 2}")
    if ptr != base + HEADER:
        errs.append(f"{path.name}: glyph ptr 0x{ptr:06X}, want 0x{base + HEADER:06X}")
    want = HEADER + 10 * stride * fh
    if len(data) != want:
        errs.append(f"{path.name}: size {len(data)}, want {want}")
    if fh < size - 4 or fh > size + 12:
        errs.append(f"{path.name}: cell height {fh} not near {size}")
    for c in range(48, 58):
        if widths[c] == 0:
            errs.append(f"{path.name}: digit {c} width is zero")
    for c in list(range(0, 48)) + list(range(58, 128)):
        if widths[c] != 0:
            errs.append(f"{path.name}: non-digit width {c} is {widths[c]}")
            break
    for c in range(48, 58):
        off = HEADER + (c - 48) * stride * fh
        if not any(data[off:off + stride * fh]):
            errs.append(f"{path.name}: digit {chr(c)} has no ink")
    return errs


def check_kanji() -> list[str]:
    errs = []
    path = ROOT / "assets/fonts/kanji128.l8"
    data = path.read_bytes()
    want = len(KANJI) * CELL * CELL
    if len(data) != want:
        errs.append(f"kanji128.l8: size {len(data)}, want {want}")
    for i in range(len(KANJI)):
        cell = data[i * CELL * CELL:(i + 1) * CELL * CELL]
        if not any(cell):
            errs.append(f"kanji128.l8: cell {i} ({KANJI[i]}) is blank")
    return errs


def main() -> int:
    errs = []
    for name, base, size in FONTS + DIGITS:
        p = ROOT / "assets/fonts" / name
        if not p.exists():
            errs.append(f"{p}: missing")
            continue
        e = (check_digits(p, base, size) if name.startswith("archivo48")
             else check_font(p, base, size))
        print(f"{name}: {'PASS' if not e else 'FAIL'} "
              f"({p.stat().st_size} bytes, base 0x{base:06X})")
        errs.extend(e)
    e = check_kanji()
    print(f"kanji128.l8: {'PASS' if not e else 'FAIL'} "
          f"({len(KANJI)} cells of {CELL}x{CELL})")
    errs.extend(e)
    if errs:
        for e in errs:
            print("  - " + e)
        return 1
    print("eve-font-check: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
