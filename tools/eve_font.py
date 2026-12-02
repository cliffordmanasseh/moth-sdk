#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Convert a TrueType font to an EVE L4 custom-font block.

The block matches the EVE FT81x L4 custom-font layout:

    0x00..0x7F  128 advance widths, one byte per character code
    0x80        format (2 = L4)
    0x84        stride in bytes (two 4-bit pixels per byte)
    0x88        cell width in pixels
    0x8C        cell height in pixels
    0x90        absolute RAM_G address of the glyph data
    0x94..      glyph data for ASCII 32..126, stride * height bytes each

    tools/eve_font.py ArchivoBlack-Regular.ttf 28 0x00050000 \
        assets/fonts/archivo28.eve

The glyph data pointer is written as base + 0x94, so upload the block at
exactly `base`.  The L4 alpha is quantised 0..15; the EVE draws the full cell
and the width table only advances the pen.
"""
from __future__ import annotations

import argparse
import struct
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

FIRST = 32
LAST = 126
NGLYPHS = LAST - FIRST + 1
HEADER = 0x94


def build(ttf: Path, size: int, base: int,
          first: int = FIRST, count: int = NGLYPHS) -> bytes:
    last = first + count - 1
    font = ImageFont.truetype(str(ttf), size)
    ascent, descent = font.getmetrics()
    fh = max(1, ascent + descent)
    widths = [0] * 128
    max_adv = 1
    for c in range(first, last + 1):
        adv = max(0, int(round(font.getlength(chr(c)))))
        widths[c] = min(255, adv)
        max_adv = max(max_adv, widths[c])
    # The cell must also hold ink that overhangs the advance (e.g. italic
    # shapes); measure the widest bbox and use it if larger.
    max_ink = 1
    for c in range(first, last + 1):
        bbox = font.getbbox(chr(c))
        max_ink = max(max_ink, bbox[2] - bbox[0])
    fw = max(max_adv, max_ink)
    if fw & 1:
        fw += 1                     # even width keeps the L4 stride exact
    stride = (fw + 1) // 2

    glyphs = bytearray()
    for c in range(first, last + 1):
        img = Image.new("L", (fw, fh), 0)
        ImageDraw.Draw(img).text((0, 0), chr(c), font=font, fill=255)
        pix = img.load()
        for y in range(fh):
            for x in range(0, fw, 2):
                hi = pix[x, y] * 15 // 255
                lo = pix[x + 1, y] * 15 // 255 if x + 1 < fw else 0
                glyphs.append((hi << 4) | lo)

    header = bytearray(HEADER)
    header[0:128] = bytes(widths)
    struct.pack_into("<IIII", header, 0x80, 2, stride, fw, fh)
    struct.pack_into("<I", header, 0x90, base + HEADER)
    return bytes(header) + bytes(glyphs)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("ttf", type=Path)
    ap.add_argument("size", type=int)
    ap.add_argument("base", type=lambda s: int(s, 0))
    ap.add_argument("out", type=Path)
    ap.add_argument("--digits", action="store_true",
                    help="digits only (first=48, 10 glyphs) for a large value font")
    args = ap.parse_args(argv)

    first, count = (48, 10) if args.digits else (FIRST, NGLYPHS)
    data = build(args.ttf, args.size, args.base, first, count)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    print(f"{args.out}: {len(data)} bytes "
          f"({count} glyphs from {first}, header {HEADER}, base 0x{args.base:06X})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
