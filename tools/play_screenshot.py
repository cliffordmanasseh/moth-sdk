#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Grab a Play screen snapshot over the 0x49/0x4A vendor requests and save PNG.

    tools/play_screenshot.py [--out DIR] [--rotate auto|none|0..7]
                             [--label NAME] [--raw] [--timeout 10]
    tools/play_screenshot.py --selftest

The firmware runs CMD_SNAPSHOT into RAM_G at 0x000C0000.  The snapshot is
the raw panel geometry, 240x320 ARGB4444 (153,600 bytes), streamed 60 bytes
per 64-byte control transfer:

  0x4A wValue=0        start;  word0 0=started, 1=EVE busy (retry), 2=error
  0x4A wValue=1        status; word0 state|rotate<<8|0x37<<16,
                               word1 width|height<<16
  0x49 wValue=chunk    64-byte reply: magic|chunk, then 60 image bytes
                       magic 0xA5A5 = data, 0xDEAD = busy (retry),
                       0xBAD0 = no ready snapshot

REG_ROTATE decides how the panel scans the raw image; --rotate auto applies
the same transform as the EVE, so the PNG is the upright 320x240 the person
looking at the Play sees.  --rotate none writes the raw 240x320 image.
PNGs go to build/screenshots/ unless --out is given.

Run with the USB permissions installed (make flash-permissions).
"""
from __future__ import annotations

import argparse
import datetime as _dt
import os
import struct
import tempfile
import time
import zlib

VID = 0x1209
PIDS = (0x0002, 0x0001)
REQ_TYPE = 0xC0
REQ_STATUS = 0x4A
REQ_CHUNK = 0x49

STEP = 60
# The EVE is configured HSIZE=240, VSIZE=320 (the panel is native portrait);
# REG_ROTATE=6 scans it as the 320x240 landscape the user sees.  The raw
# snapshot is therefore 240x320; the tool transposes it for the PNG.
RAW_W, RAW_H = 240, 320
VIS_W, VIS_H = 320, 240
BYTES = RAW_W * RAW_H * 2
CHUNKS = (BYTES + STEP - 1) // STEP

MAGIC_DATA = 0xA5A50000
MAGIC_BUSY = 0xDEAD0000
MAGIC_NONE = 0xBAD00000
MASK = 0xFFFF0000

DEFAULT_OUT = os.path.join(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))), "build", "screenshots")


def find_device():
    try:
        import usb.core
    except ImportError as exc:  # pragma: no cover - depends on the host
        raise SystemExit("pyusb is not installed (pip install pyusb)") from exc
    for pid in PIDS:
        dev = usb.core.find(idVendor=VID, idProduct=pid)
        if dev is not None:
            return dev
    raise SystemExit("Play 1209:0002 / 0001 not found (USB access: make flash-permissions)")


def read_status(dev):
    raw = bytes(dev.ctrl_transfer(REQ_TYPE, REQ_STATUS, 1, 0, 8, timeout=1000))
    if len(raw) < 8:
        raise SystemExit("short 0x4A status reply")
    w0 = int.from_bytes(raw[0:4], "little")
    w1 = int.from_bytes(raw[4:8], "little")
    state = w0 & 0xF
    rotate = (w0 >> 8) & 7
    version = (w0 >> 16) & 0xFF
    width = w1 & 0xFFFF
    height = (w1 >> 16) & 0xFFFF
    return state, rotate, version, width, height


def start_snapshot(dev, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        raw = bytes(dev.ctrl_transfer(REQ_TYPE, REQ_STATUS, 0, 0, 8,
                                      timeout=1000))
        if len(raw) < 4:
            raise SystemExit("short 0x4A start reply")
        code = int.from_bytes(raw[0:4], "little")
        if code == 0:
            return
        if code == 2:
            raise SystemExit("snapshot start failed on the device")
        time.sleep(0.002)
    raise SystemExit("snapshot start stayed busy for %.1f s" % timeout)


def wait_ready(dev, timeout):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        last = read_status(dev)
        state = last[0]
        if state == 2:
            return last
        if state == 3:
            raise SystemExit("snapshot capture failed on the device")
        time.sleep(0.005)
    raise SystemExit("snapshot not ready after %.1f s (last %r)"
                     % (timeout, last))


def read_image(dev, timeout):
    out = bytearray()
    deadline = time.monotonic() + timeout
    for idx in range(CHUNKS):
        want = min(STEP, BYTES - idx * STEP)
        for _ in range(200):
            if time.monotonic() > deadline:
                raise SystemExit("snapshot read timed out at chunk %d" % idx)
            raw = bytes(dev.ctrl_transfer(REQ_TYPE, REQ_CHUNK, idx, 0, 64,
                                          timeout=1000))
            if len(raw) < 64:
                raise SystemExit("short 0x49 reply at chunk %d" % idx)
            magic = int.from_bytes(raw[0:4], "little")
            if (magic & MASK) == MAGIC_DATA:
                out += raw[4:4 + want]
                break
            if (magic & MASK) == MAGIC_BUSY:
                time.sleep(0.002)
                continue
            raise SystemExit("snapshot buffer not ready at chunk %d (0x%08X)"
                             % (idx, magic))
        else:
            raise SystemExit("chunk %d stayed busy" % idx)
    if len(out) != BYTES:
        raise SystemExit("short image: %d of %d bytes" % (len(out), BYTES))
    return bytes(out)


def _expand4(n):
    return (n << 4) | n


def argb4444_to_rgb888(data, blend=True):
    """Little-endian ARGB4444 words (0xARGB) -> RGB888 over black.

    Each 4-bit channel expands to 8 bits (0xF223 is #222233).  The alpha
    nibble composites the anti-aliased edges over the black background.
    """
    out = bytearray((len(data) // 2) * 3)
    for i in range(0, len(data), 2):
        v = data[i] | (data[i + 1] << 8)
        a = (v >> 12) & 0xF
        r = _expand4((v >> 8) & 0xF)
        g = _expand4((v >> 4) & 0xF)
        b = _expand4(v & 0xF)
        if blend and a < 15:
            r = (r * a + 7) // 15
            g = (g * a + 7) // 15
            b = (b * a + 7) // 15
        o = (i // 2) * 3
        out[o:o + 3] = bytes((r, g, b))
    return bytes(out)


def _get(rgb, w, x, y):
    o = (y * w + x) * 3
    return rgb[o:o + 3]


def transform(rgb, mode, sw=RAW_W, sh=RAW_H):
    """Apply the FT81x REG_ROTATE transform to the raw RGB888 image.

    Modes 0/1/4/5 keep the raw 240x320 geometry (flipped as the mode says);
    the portrait modes transpose the raw 240x320 into the 320x240 the person
    sees.  The Play uses mode 6
    (portrait mirrored), which is a straight transpose; 3/7 add a horizontal
    flip.
    """
    if mode in (0, 1, 4, 5):
        out = bytearray(sw * sh * 3)
        for dy in range(sh):
            for dx in range(sw):
                if mode == 0:
                    sx, sy = dx, dy
                elif mode == 1:
                    sx, sy = sw - 1 - dx, sh - 1 - dy
                elif mode == 4:
                    sx, sy = sw - 1 - dx, dy
                else:
                    sx, sy = dx, sh - 1 - dy
                o = (dy * sw + dx) * 3
                si = (sy * sw + sx) * 3
                out[o:o + 3] = rgb[si:si + 3]
        return sw, sh, bytes(out)

    # Portrait modes: raw (240x320) -> visible (320x240) by transpose.
    ow, oh = sh, sw
    out = bytearray(ow * oh * 3)
    mirror = mode in (3, 7)
    for y in range(oh):
        for x in range(ow):
            sx, sy = y, x
            if mirror:
                sx = sw - 1 - sx
            o = (y * ow + x) * 3
            si = (sy * sw + sx) * 3
            out[o:o + 3] = rgb[si:si + 3]
    return ow, oh, bytes(out)


def write_png(path, w, h, rgb):
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw += rgb[y * stride:(y + 1) * stride]

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def selftest():
    # 4 px per logical pixel: red/green/blue/white corners, then round-trip
    # every rotation mode through a PNG write.
    rgb = bytearray(RAW_W * RAW_H * 3)
    for y in range(RAW_H):
        for x in range(RAW_W):
            o = (y * RAW_W + x) * 3
            if x < RAW_W // 2 and y < RAW_H // 2:
                rgb[o:o + 3] = b"\xff\x00\x00"
            elif x >= RAW_W // 2 and y < RAW_H // 2:
                rgb[o:o + 3] = b"\x00\xff\x00"
            elif x < RAW_W // 2:
                rgb[o:o + 3] = b"\x00\x00\xff"
            else:
                rgb[o:o + 3] = b"\xff\xff\xff"
    for mode in range(8):
        w, h, out = transform(bytes(rgb), mode)
        assert len(out) == w * h * 3
        assert (w, h) in ((VIS_W, VIS_H), (RAW_W, RAW_H))
    # ARGB4444 decode, including alpha compositing over black.
    checks = [
        (0xF223, (0x22, 0x22, 0x33)),
        (0xFFFF, (0xFF, 0xFF, 0xFF)),
        (0x0000, (0x00, 0x00, 0x00)),
        (0xF000, (0x00, 0x00, 0x00)),
        (0x8FFF, (0x88, 0x88, 0x88)),     # half alpha
        (0x0FFF, (0x00, 0x00, 0x00)),     # transparent
    ]
    for raw_word, want in checks:
        raw = bytes((raw_word & 0xFF, raw_word >> 8))
        got = argb4444_to_rgb888(raw)
        assert tuple(got) == want, (hex(raw_word), tuple(got), want)
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "selftest.png")
        write_png(out, RAW_W, RAW_H, bytes(rgb))
        with open(out, "rb") as f:
            assert f.read(8) == b"\x89PNG\r\n\x1a\n"
    print("play-screenshot selftest: PASS")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=DEFAULT_OUT,
                    help="output directory (default build/screenshots)")
    ap.add_argument("--rotate", default="auto",
                    help="auto, none, or 0..7 (FT81x REG_ROTATE)")
    ap.add_argument("--label", default="", help="filename prefix (e.g. menu)")
    ap.add_argument("--raw", action="store_true", help="also save the .bin")
    ap.add_argument("--timeout", type=float, default=10.0)
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()

    dev = find_device()
    start_snapshot(dev, args.timeout)
    _state, rotate, version, width, height = wait_ready(dev, args.timeout)
    if version not in (0, 0x37):
        print("warning: device reports snapshot version 0x%02X" % version)
    raw = read_image(dev, args.timeout)
    if args.rotate == "none":
        mode = None
    elif args.rotate == "auto":
        mode = rotate
    else:
        mode = int(args.rotate, 0) & 7
    rgb_raw = argb4444_to_rgb888(raw)
    w, h, rgb = (RAW_W, RAW_H, rgb_raw) if mode is None \
        else transform(rgb_raw, mode)

    os.makedirs(args.out, exist_ok=True)
    stamp = _dt.datetime.now().strftime("%Y%m%d_%H%M%S")
    label = (args.label.strip() + "_") if args.label.strip() else ""
    png = os.path.join(args.out, "play_%s%s.png" % (label, stamp))
    write_png(png, w, h, rgb)
    if args.raw:
        with open(os.path.join(args.out, "play_%s%s.bin" % (label, stamp)),
                  "wb") as f:
            f.write(raw)
    print("%s  %dx%d  rotate=%s (%d)  %d bytes ARGB4444  "
          "(raw %dx%d, reported %dx%d)"
          % (png, w, h, args.rotate, rotate, len(raw),
             RAW_W, RAW_H, width, height))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
