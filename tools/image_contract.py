#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Image contract for the Play MK66 bootloader window.

The bootloader final-acks a 0xB1000 image.  A valid image must have:
  - exactly the 0xB1000 window (padding included)
  - SP in SRAM, 8-byte aligned
  - reset vector Thumb, after the vector table, inside the window
  - the FTFE flash-config field at 0x400
  - a non-empty vector table at 0
An invalid image stays in update mode; a valid one jumps.

libplay images also carry an identity word at APP_ID_OFFSET (the .app_id
section of every libplay linker script): the CRC32 of the padded window with
that word zeroed.  tools/make_app_image.py writes it, the firmware reports it
as hal_build_id, and tools/play_flash.py checks both.
"""
import struct
import zlib

WINDOW = 0xB1000
FLASH_CONFIG = bytes.fromhex("ff ff ff ff ff ff ff ff ff ff ff ff de f9 ff ff")
SRAM_RANGES = ((0x1FFF0000, 0x1FFFFFFF), (0x20000000, 0x20030000))
APP_ID_OFFSET = 0x410


def app_id_crc(data):
    """CRC32 of the image with the app id word zeroed."""
    z = bytearray(data)
    z[APP_ID_OFFSET:APP_ID_OFFSET + 4] = b"\0\0\0\0"
    return zlib.crc32(z) & 0xFFFFFFFF


def stored_app_id(data):
    return struct.unpack_from("<I", data, APP_ID_OFFSET)[0]


def _u32(data, off):
    return struct.unpack_from("<I", data, off)[0]


def validate(data):
    checks = []

    def check(name, ok, detail=""):
        checks.append({"name": name, "ok": bool(ok), "detail": detail})

    size = len(data)
    check("full 0xB1000 window", size == WINDOW, f"size={size:#x}")
    sp = _u32(data, 0) if size >= 4 else 0
    rv = _u32(data, 4) if size >= 8 else 0
    sp_ok = any(a <= sp <= b for a, b in SRAM_RANGES) and (sp & 7) == 0
    check("initial SP in SRAM, 8-byte aligned", sp_ok, f"SP={sp:#010x}")
    thumb = (rv & 1) != 0
    target = rv & ~1
    vec_ok = thumb and 0x1D0 <= target < min(size, WINDOW)
    check("reset vector Thumb inside window", vec_ok, f"reset={rv:#010x}")
    config_ok = size >= 0x410 and data[0x400:0x410] == FLASH_CONFIG
    check("FTFE flash-config field", config_ok,
          data[0x400:0x410].hex(" ") if size >= 0x410 else "missing")
    nonzero = size >= 0x20 and any(data[0:0x20])
    check("vector table present", nonzero)

    ok = all(c["ok"] for c in checks)
    return {
        "jump": ok,
        "mode": "jump" if ok else "update",
        "checks": checks,
    }


def report(result):
    for c in result["checks"]:
        print(f"  {'PASS' if c['ok'] else 'FAIL'}  {c['name']}  ({c['detail']})")
    print(f"  decision: {result['mode']}")
