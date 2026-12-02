#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read the selftest table from the Play over EP0 vendor request 0x42.

The selftest image stores two words per module: modules 0..3 in
hal_debug_sd[0..7], modules 4..7 in hal_debug_video[0..7], modules 8..11 in
hal_debug_input[0..7], module 12 in video[8..9], and module 13 (audio) in
hal_debug_extra[0..1] at bytes 128..135 of the 144-byte reply; extra[2] is
the live audio callback count and extra[3] the codec id/rc.  Each pair is:
  word 2*i     packed result: status (0 PASS, 1 FAIL, 2 SKIP, 3 RUN),
               code, module id
  word 2*i+1   detail (module-specific)

    tools/selftest_read.py [--timeout 300] [--out build/results] [--force]

It prints the table, exits non-zero on any FAIL (or a timeout while RUN),
and writes the result to build/results/<date>_<build id>.md.
"""
from __future__ import annotations

import argparse
import datetime as _dt
import sys
import time
from pathlib import Path

import usb.core

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUT = ROOT / "build" / "results"
REPLY_LEN = 144

VID, PIDS = 0x1209, (0x0002, 0x0001)
REQ_TYPE, REQ = 0xC0, 0x42
NAMES = ["clock", "sdram", "usb", "sd", "display", "i2c", "keypad",
         "buttons", "knobs", "encoder", "leds", "sdwrite", "midi", "audio"]
STATUS = {0: "PASS", 1: "FAIL", 2: "SKIP", 3: "RUN"}


def read_block(dev) -> bytes:
    return bytes(dev.ctrl_transfer(REQ_TYPE, REQ, 0, 0, REPLY_LEN, timeout=1000))


def decode(data: bytes):
    if len(data) < REPLY_LEN:
        raise ValueError("0x42 reply is %d bytes, want %d" % (len(data), REPLY_LEN))
    build = int.from_bytes(data[14:18], "little")
    sd = [int.from_bytes(data[18 + i * 4:22 + i * 4], "little")
          for i in range(8)]
    video = [int.from_bytes(data[50 + i * 4:54 + i * 4], "little")
             for i in range(10)]
    inp = [int.from_bytes(data[90 + i * 4:94 + i * 4], "little")
           for i in range(8)]
    extra = [int.from_bytes(data[128 + i * 4:132 + i * 4], "little")
             for i in range(4)]
    rows = []
    for i, name in enumerate(NAMES):
        if i < 4:
            packed, detail = sd[2 * i], sd[2 * i + 1]
        elif i < 8:
            packed, detail = video[2 * (i - 4)], video[2 * (i - 4) + 1]
        elif i < 12:
            packed, detail = inp[2 * (i - 8)], inp[2 * (i - 8) + 1]
        elif i == 12:
            packed, detail = video[8], video[9]
        else:
            packed, detail = extra[2 * (i - 13)], extra[2 * (i - 13) + 1]
        status = packed & 0xFF
        code = (packed >> 8) & 0xFF
        rows.append({
            "module": name,
            "status": status,
            "status_name": STATUS.get(status, "?"),
            "code": code,
            "detail": detail,
        })
    return data[0], data[1], build, rows


def render(stage: int, sub: int, build: int, rows) -> str:
    out = [
        "| Module | Result | Code | Detail |",
        "|---|---|---:|---|",
    ]
    for r in rows:
        out.append("| %s | %s | %d | 0x%08X |"
                   % (r["module"], r["status_name"], r["code"], r["detail"]))
    out += [
        "",
        "App: `selftest`  ",
        "Stage: `0x%02X` sub %d  " % (stage, sub),
        "Build: `0x%08X`" % build,
    ]
    return "\n".join(out)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--timeout", type=float, default=300.0,
                    help="seconds to wait for the selftest to finish (default 300)")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT,
                    help="result directory (default build/results)")
    ap.add_argument("--force", action="store_true",
                    help="decode one block even if the stage is not 0x41")
    args = ap.parse_args(argv)

    dev = None
    for pid in PIDS:
        dev = usb.core.find(idVendor=VID, idProduct=pid)
        if dev is not None:
            break
    if dev is None:
        print("device 1209:0002 / 1209:0001 not found")
        return 1

    deadline = time.monotonic() + args.timeout
    last = None
    while True:
        try:
            last = read_block(dev)
        except usb.core.USBError as exc:
            print("USB error: %s" % exc)
            return 1
        if last[0] == 0x41:                  # selftest done
            break
        if args.force:
            break
        if time.monotonic() >= deadline:
            print("timeout waiting for selftest stage 0x41 (last 0x%02X)" % last[0])
            break
        time.sleep(0.5)

    try:
        stage, sub, build, rows = decode(last)
    except ValueError as exc:
        print(exc)
        return 1
    text = render(stage, sub, build, rows)
    print(text)

    outdir = args.out
    outdir.mkdir(parents=True, exist_ok=True)
    path = outdir / ("%s_0x%08X.md" % (_dt.date.today().isoformat(), build))
    path.write_text("# Selftest result\n\n" + text + "\n")
    print("\nwrote %s" % path)

    if stage != 0x41 and not args.force:
        return 1
    return 0 if all(r["status"] != 1 for r in rows) else 1


if __name__ == "__main__":
    raise SystemExit(main())
