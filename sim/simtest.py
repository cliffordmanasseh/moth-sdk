#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the play-sim scripts in sim/tests headless and compare the shots.

Each sim/tests/<test>.txt starts with `# app: <app>` (the binary in
build/sim/) and may say `# card: <name>`: tests that name the same card share
one SD image, in file-name order (save in one test, load in the next).
Every other test gets a fresh card.

    python3 sim/simtest.py --root . --lp .            compare with sim/golden/
    python3 sim/simtest.py --root . --lp . --update   accept the current shots

(`make sim-test` / `make sim-golden` run exactly these.)  --root is the
checkout that holds the tests (<root>/sim/tests), goldens (<root>/sim/golden)
and binaries (<root>/build/sim); --lp is the libplay checkout, used for
tests/fat32/mkimage.py.  In this repo both are `.`; an app in its own repo
passes its own root and the path to this SDK.

A shot that differs from its golden fails, and <shot>_diff.png (changed
pixels in magenta) is written next to it.  Shots are screen pixels from the
simulator: a layout and logic regression check.  The goldens are for the
default raster backend (SIM_EVE=raster).
"""
from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageChops

SCRIPT_ROOT = Path(__file__).resolve().parents[1]


def header(path: Path, key: str) -> str | None:
    for line in path.read_text().splitlines():
        m = re.match(rf"#\s*{key}:\s*(\S+)", line)
        if m:
            return m.group(1)
    return None


def compare(shot: Path, gold: Path) -> int:
    a = Image.open(shot).convert("RGB")
    b = Image.open(gold).convert("RGB")
    if a.size != b.size:
        return a.size[0] * a.size[1]
    diff = ImageChops.difference(a, b).convert("L").point(lambda v: 255 if v else 0)
    if diff.getbbox() is None:
        return 0
    n = diff.histogram()[255]
    if n:
        out = a.copy()
        out.paste((255, 0, 255), mask=diff)
        out.save(shot.with_name(shot.stem + "_diff.png"))
    return n


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=".", help="app checkout (tests, goldens, build/sim)")
    ap.add_argument("--lp", default=str(SCRIPT_ROOT),
                    help="libplay checkout (for mkimage.py); default: this file's repo")
    ap.add_argument("--update", action="store_true", help="copy the shots to sim/golden")
    args = ap.parse_args()

    ROOT = Path(args.root).resolve()
    LP = Path(args.lp).resolve()
    B = ROOT / "build" / "sim"

    mkimage = LP / "tests" / "fat32" / "mkimage.py"
    blank = B / "test" / "blank_card.img"
    blank.parent.mkdir(parents=True, exist_ok=True)
    if not blank.exists():
        subprocess.run([sys.executable, str(mkimage), str(blank)], check=True,
                       stdout=subprocess.DEVNULL)

    cards: dict[str, Path] = {}
    failed = 0
    for test in sorted((ROOT / "sim" / "tests").glob("*.txt")):
        name = test.stem
        app = header(test, "app")
        if not app or not (B / app).exists():
            print(f"FAIL {name}: no `# app:` line or build/sim/{app} is not built")
            failed += 1
            continue
        card_name = header(test, "card")
        if card_name and card_name in cards:
            card = cards[card_name]
        else:
            card = B / "test" / f"{card_name or name}.img"
            shutil.copyfile(blank, card)
            if card_name:
                cards[card_name] = card
        out = B / "test" / name
        shutil.rmtree(out, ignore_errors=True)
        r = subprocess.run([str(B / app), "--headless", "--script", str(test),
                            "--shots", str(out), "--sd", str(card), "--name", name],
                           cwd=ROOT, capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            print(f"FAIL {name}: exit {r.returncode}\n{r.stderr.strip()}")
            failed += 1
            continue
        gold_dir = ROOT / "sim" / "golden" / name
        for shot in sorted(out.glob("*.png")):
            if shot.stem.endswith("_diff"):
                continue
            gold = gold_dir / shot.name
            if args.update:
                gold_dir.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(shot, gold)
                print(f"golden {name}/{shot.name}")
            elif not gold.exists():
                print(f"FAIL {name}/{shot.name}: no golden (run make sim-golden)")
                failed += 1
            else:
                n = compare(shot, gold)
                if n:
                    print(f"FAIL {name}/{shot.name}: {n} pixels differ "
                          f"(see {shot.with_name(shot.stem + '_diff.png').relative_to(ROOT)})")
                    failed += 1
                else:
                    print(f"ok   {name}/{shot.name}")
    print("sim-test:", "FAIL" if failed else "PASS", f"({failed} failures)" if failed else "")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
