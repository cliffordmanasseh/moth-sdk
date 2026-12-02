#!/usr/bin/env python3
"""Convert a Polyend Play top-down photo into a PPM skin for play-sim.

Crops the studio margin around the unit and outputs a P6 binary PPM plus an
optional debug overlay PNG verifying all control coordinates.
"""

import argparse
from pathlib import Path
from PIL import Image, ImageDraw

# Source crop in 2200x1635 photo space (leaves ~21px margin around chassis).
SRC_W, SRC_H = 2200, 1635
CROP = (100, 80, 2100, 1556)  # 2000 x 1476
CW = CROP[2] - CROP[0]
CH = CROP[3] - CROP[1]


def norm_rect(x0, y0, x1, y1):
    return (
        (x0 - CROP[0]) / CW,
        (y0 - CROP[1]) / CH,
        (x1 - CROP[0]) / CW,
        (y1 - CROP[1]) / CH,
    )


def norm_pt(x, y):
    return ((x - CROP[0]) / CW, (y - CROP[1]) / CH)


# Measured pixel coordinates in the original 2200x1635 image:
# LCD screen active area (4:3 centered inside glass 338..744 x 228..540)
SCREEN_RECT = (339, 232, 743, 535)

# Screen keys: 2 left of screen, 3 below screen (matching sim_screen_key_ch[5])
SCREEN_KEYS = [
    (189, 235, 297, 344),   # 0: ch 0 (screen1 / A)
    (189, 415, 297, 523),   # 1: ch 3 (screen2 / B)
    (352, 566, 460, 674),   # 2: ch 7 (screen3 / Prev)
    (483, 566, 591, 674),   # 3: ch 8 (screen4 / Play)
    (615, 566, 723, 674),   # 4: ch 9 (screen5 / Next)
]

# Right 2x3 buttons (matching sim_right_btn_ch[6]: Fill, Patterns, Save, Copy, View, Shift)
RIGHT_BTNS = [
    (1722, 218, 1826, 324),  # 0: ch 1 (Fill / Delete)
    (1900, 218, 2006, 324),  # 1: ch 2 (Patterns / Audio/MIDI)
    (1722, 392, 1826, 498),  # 2: ch 4 (Save / Reset)
    (1900, 392, 2006, 498),  # 3: ch 5 (Copy / Paste)
    (1722, 566, 1826, 672),  # 4: ch 11 (View / Master FX)
    (1900, 566, 2006, 672),  # 5: ch 10 (Shift)
]

# 15 rotary knobs (3 rows x 5 cols): cap top center + radius
KNOB_X0, KNOB_DX = 861.5, 184.5
KNOB_Y0, KNOB_DY = 262.0, 178.25
KNOB_R = 36.0

# Encoder center + radius
ENC_CX, ENC_CY, ENC_R = 226.5, 617.5, 44.0

# 8x20 pad grid: measured edges in 2200x1635 photo
PAD_COL_X = [
    (207, 279), (297, 369), (388, 460), (478, 550),
    (570, 640), (660, 730), (750, 820), (840, 910),
    (930, 1000), (1020, 1090), (1110, 1180), (1201, 1270),
    (1292, 1362), (1382, 1452), (1472, 1542), (1562, 1633),
    (1652, 1724), (1742, 1814), (1832, 1905), (1922, 1995),
]
PAD_ROW_Y = [
    (748, 817), (837, 907), (927, 997), (1017, 1087),
    (1108, 1179), (1197, 1269), (1287, 1359), (1377, 1449),
]


def draw_debug(im: Image.Image, out_path: Path) -> None:
    dbg = im.copy()
    d = ImageDraw.Draw(dbg)
    W, H = dbg.size

    def to_px(r):
        nr = norm_rect(*r)
        return (nr[0] * W, nr[1] * H, nr[2] * W, nr[3] * H)

    d.rectangle(to_px(SCREEN_RECT), outline=(0, 255, 255), width=2)
    for r in SCREEN_KEYS:
        d.rectangle(to_px(r), outline=(255, 200, 0), width=2)
    for r in RIGHT_BTNS:
        d.rectangle(to_px(r), outline=(0, 255, 120), width=2)
    for row in range(3):
        for col in range(5):
            nx, ny = norm_pt(KNOB_X0 + col * KNOB_DX, KNOB_Y0 + row * KNOB_DY)
            nr = (KNOB_R / CW) * W
            cx, cy = nx * W, ny * H
            d.ellipse((cx - nr, cy - nr, cx + nr, cy + nr), outline=(255, 80, 80), width=2)
    ex, ey = norm_pt(ENC_CX, ENC_CY)
    er = (ENC_R / CW) * W
    d.ellipse((ex * W - er, ey * H - er, ex * W + er, ey * H + er), outline=(120, 180, 255), width=2)
    for r0, r1 in PAD_ROW_Y:
        for c0, c1 in PAD_COL_X:
            d.rectangle(to_px((c0, r0, c1, r1)), outline=(255, 0, 255), width=1)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    dbg.save(out_path)


def print_c_coords() -> None:
    sr = norm_rect(*SCREEN_RECT)
    print(f"SCREEN: {{ {sr[0]:.6f}f, {sr[1]:.6f}f, {sr[2]:.6f}f, {sr[3]:.6f}f }}")
    print("SCREEN_KEYS:")
    for r in SCREEN_KEYS:
        nr = norm_rect(*r)
        print(f"    {{ {nr[0]:.6f}f, {nr[1]:.6f}f, {nr[2]:.6f}f, {nr[3]:.6f}f }},")
    print("RIGHT_BTNS:")
    for r in RIGHT_BTNS:
        nr = norm_rect(*r)
        print(f"    {{ {nr[0]:.6f}f, {nr[1]:.6f}f, {nr[2]:.6f}f, {nr[3]:.6f}f }},")
    print(f"KNOB_GRID: x0={(KNOB_X0 - CROP[0]) / CW:.6f}f, dx={KNOB_DX / CW:.6f}f, "
          f"y0={(KNOB_Y0 - CROP[1]) / CH:.6f}f, dy={KNOB_DY / CH:.6f}f, r={KNOB_R / CW:.6f}f")
    ex, ey = norm_pt(ENC_CX, ENC_CY)
    print(f"ENCODER: cx={ex:.6f}f, cy={ey:.6f}f, r={ENC_R / CW:.6f}f")
    print("PAD_COL_X0 / X1:")
    print("    x0:", ", ".join(f"{(c0 - CROP[0]) / CW:.6f}f" for c0, _ in PAD_COL_X))
    print("    x1:", ", ".join(f"{(c1 - CROP[0]) / CW:.6f}f" for _, c1 in PAD_COL_X))
    print("PAD_ROW_Y0 / Y1:")
    print("    y0:", ", ".join(f"{(r0 - CROP[1]) / CH:.6f}f" for r0, _ in PAD_ROW_Y))
    print("    y1:", ", ".join(f"{(r1 - CROP[1]) / CH:.6f}f" for _, r1 in PAD_ROW_Y))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("input", help="Path to Polyend Play photo (.webp/.png/.jpg)")
    ap.add_argument("-o", "--output", default="build/sim/play_skin.ppm")
    ap.add_argument("--width", type=int, default=1600)
    ap.add_argument("--debug", default="")
    ap.add_argument("--print-coords", action="store_true")
    args = ap.parse_args()

    if args.width <= 0:
        ap.error("--width must be positive")
    resample = getattr(Image, "Resampling", Image).LANCZOS
    im = Image.open(args.input).convert("RGB")
    if im.size != (SRC_W, SRC_H):
        im = im.resize((SRC_W, SRC_H), resample)
    im = im.crop(CROP)
    h = round(args.width * CH / CW)
    im = im.resize((args.width, h), resample)

    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    im.save(out, format="PPM")
    print(f"Wrote {out} ({im.size[0]}x{im.size[1]})")

    if args.debug:
        draw_debug(im, Path(args.debug))
        print(f"Wrote {args.debug}")
    if args.print_coords:
        print_c_coords()


if __name__ == "__main__":
    main()
