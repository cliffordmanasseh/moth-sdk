#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for tools/play_flash.py: image contract, app id and region guard.

No USB is touched.  Run with `python3 tests/flash/test_flash.py` or
`make flash-test`.
"""
from __future__ import annotations

import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import image_contract  # noqa: E402
import ppf  # noqa: E402
import play_flash  # noqa: E402

WINDOW = play_flash.APP_WINDOW
FCFG = bytes.fromhex("ff ff ff ff ff ff ff ff ff ff ff ff de f9 ff ff")
APP_ID = image_contract.APP_ID_OFFSET


def make_image(app_id: str = "good", reset: int = 0x1D1) -> bytearray:
    """A padded window; app_id is "good", "none" (zero word) or "bad"."""
    data = bytearray([0xFF]) * WINDOW
    struct.pack_into("<II", data, 0, 0x20030000, reset)
    data[0x400:0x410] = FCFG
    data[0x800:0x810] = bytes(range(16))          # some "code"
    data[APP_ID:APP_ID + 4] = b"\0\0\0\0"
    if app_id != "none":
        crc = image_contract.app_id_crc(data)
        if app_id == "bad":
            crc ^= 1
        struct.pack_into("<I", data, APP_ID, crc)
    return data


def make_ppf(tmp: Path, app_id: str = "good",
             extra: int | None = None, reset: int = 0x1D1) -> Path:
    data = make_image(app_id, reset)
    mem = {i: b for i, b in enumerate(data)}
    if extra is not None:
        mem[extra] = 0
    path = tmp / "test_p0_0xb1000.ppf"
    path.write_bytes(ppf.mem_to_hex(mem, start=reset))
    return path


class FlashImageTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_valid_image_has_app_id(self):
        info = play_flash.load_image(make_ppf(self.dir))
        self.assertEqual(info["size"], WINDOW)
        self.assertEqual(info["app_id"],
                         image_contract.app_id_crc(make_image()))
        self.assertNotEqual(info["app_id"], 0)
        self.assertEqual(info["sp"], 0x20030000)
        self.assertEqual(info["entry"], 0x1D1)

    def test_raw_bin_refused(self):
        raw = self.dir / "app.bin"
        raw.write_bytes(b"\x00" * 64)
        with self.assertRaises(play_flash.ImageError):
            play_flash.load_image(raw)

    def test_missing_app_id_refused(self):
        with self.assertRaises(play_flash.ImageError):
            play_flash.load_image(make_ppf(self.dir, app_id="none"))

    def test_modified_image_refused(self):
        with self.assertRaises(play_flash.ImageError):
            play_flash.load_image(make_ppf(self.dir, app_id="bad"))

    def test_outside_window_refused(self):
        with self.assertRaises(play_flash.ImageError):
            play_flash.load_image(make_ppf(self.dir, extra=WINDOW))

    def test_second_region_refused(self):
        with self.assertRaises(play_flash.ImageError):
            play_flash.load_image(make_ppf(self.dir, extra=0x60020000))

    def test_bad_reset_refused(self):
        with self.assertRaises(play_flash.ImageError):
            play_flash.load_image(make_ppf(self.dir, reset=0x20000000))

    def test_dry_run_exit_codes(self):
        good = make_ppf(self.dir)
        self.assertEqual(play_flash.main(["--dry-run", str(good)]), 0)
        raw = self.dir / "app.bin"
        raw.write_bytes(b"\x00" * 64)
        self.assertEqual(play_flash.main(["--dry-run", str(raw)]), 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
