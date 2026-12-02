#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the kanji bitmap atlas that hal_ui_kanji() draws from.

EVE custom fonts cover ASCII only, so large kanji are drawn as bitmaps.  This
tool renders 13 decorative kanji (遊 拍 型 曲 弾 線 時 電 音 操 格 系 双) from a
TrueType font into one row of L8 cells: 128x128 by default, one byte of
alpha per pixel.  The atlas is uploaded to RAM_G and hal_ui_kanji() picks one
cell by index.

    tools/kanji_atlas.py assets/fonts/DelaGothicOne-Regular.ttf \
        assets/fonts/kanji128.l8

Besides the .l8 atlas it writes a .json next to it (assets/fonts/kanji128.json
for the command above): the glyph index map (index -> character) apps use
to choose the hal_ui_kanji() index for a character.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

KANJI = "遊拍型曲弾線時電音操格系双"
CELL = 128


def build(ttf: Path, cell: int = CELL) -> tuple[bytes, list[dict]]:
    font = ImageFont.truetype(str(ttf), cell)
    out = bytearray()
    manifest = []
    for i, ch in enumerate(KANJI):
        img = Image.new("L", (cell, cell), 0)
        draw = ImageDraw.Draw(img)
        bbox = draw.textbbox((0, 0), ch, font=font)
        x = (cell - (bbox[2] - bbox[0])) // 2 - bbox[0]
        y = (cell - (bbox[3] - bbox[1])) // 2 - bbox[1]
        draw.text((x, y), ch, font=font, fill=255)
        out.extend(img.tobytes())
        manifest.append({"index": i, "char": ch, "cell": cell})
    return bytes(out), manifest


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ttf", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--cell", type=int, default=CELL)
    args = ap.parse_args(argv)

    data, manifest = build(args.ttf, args.cell)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    args.out.with_suffix(".json").write_text(
        json.dumps({"cell": args.cell, "glyphs": manifest}, indent=2) + "\n")
    print(f"{args.out}: {len(data)} bytes, {len(manifest)} glyphs "
          f"of {args.cell}x{args.cell} L8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
