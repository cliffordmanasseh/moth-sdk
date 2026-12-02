#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Safe Play application flasher with host read-back verification.

    tools/play_flash.py IMAGE [--dry-run] [--verify-only] [--no-verify]
                                 [--wait S] [--results auto|none]

IMAGE is a make-built `*_p0_0xb1000.ppf`, or an app name such as `selftest`
which resolves to `build/selftest_p0_0xb1000.ppf`.

Safety rules:
  * only the application window 0x0..0xB1000 is erased/written; any PPF
    record outside that window is refused, so the bootloader is never touched;
  * the PPF must be a single application image that passes the bootloader
    contract (SP, reset vector, FCFG, vector table);
  * the image must carry a valid libplay app id at 0x410: the CRC32 that
    tools/make_app_image.py patches in, which the firmware reports in 0x42
    bytes 14..17.  A raw .bin, a multi-region PPF or an image without a
    matching app id is refused before USB is opened.

After flashing, the bootloader's final status (its own verification) must be
0.  The Play does not self-reset, so power-cycle it; the tool then waits for
the app, compares the reported app id, reads the 0xB1000 window back through
vendor request 0x48 and compares SHA-256.  `--results auto` runs
tools/selftest_read.py when the running app is the selftest.
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import image_contract  # noqa: E402
import ppf  # noqa: E402

VID, BOOT_PID = 0x16D0, 0x0EA0
APP_VID, APP_PIDS = 0x1209, (0x0001, 0x0002)
APP_BASE = 0x0
APP_WINDOW = 0xB1000
SECTOR = 0x1000
CHUNK = 32
READ_CHUNK = 64   # 0x48 wValue is a 64-byte chunk index
READ_CHUNKS = APP_WINDOW // READ_CHUNK


class ImageError(Exception):
    """The file is not a safe, make-built application image."""


class FlashError(Exception):
    """The device or the USB operation failed."""


def find_app_id(data: bytes) -> int:
    stored = image_contract.stored_app_id(data)
    if stored in (0, 0xFFFFFFFF):
        raise ImageError(
            f"no app id at {image_contract.APP_ID_OFFSET:#x}; build the .ppf "
            "with tools/make_app_image.py (make <app>-image)")
    want = image_contract.app_id_crc(data)
    if stored != want:
        raise ImageError(
            f"app id {stored:#010x} does not match the image CRC32 "
            f"{want:#010x}; the image was modified after packaging")
    return stored


def load_image(path: Path) -> dict:
    path = Path(path)
    if path.suffix.lower() != ".ppf":
        raise ImageError(f"{path}: not a .ppf (a make-built application image is required)")
    try:
        mem, _start = ppf.hex_to_mem(path)
    except (OSError, ValueError) as exc:
        raise ImageError(f"{path}: invalid Intel HEX/PPF: {exc}") from exc
    segs = ppf.segments(mem)
    if not segs:
        raise ImageError(f"{path}: empty image")
    for a, b in segs:
        if a < APP_BASE or b >= APP_WINDOW:
            raise ImageError(
                f"{path}: region {a:#x}..{b:#x} is outside the app window "
                f"{APP_BASE:#x}..{APP_WINDOW - 1:#x}; refusing to touch the bootloader"
            )

    data = bytearray([0xFF]) * APP_WINDOW
    for a, b in segs:
        for i in range(a, b + 1):
            data[i] = mem[i]

    result = image_contract.validate(bytes(data))
    if not result["jump"]:
        bad = "; ".join(c["name"] for c in result["checks"] if not c["ok"])
        raise ImageError(f"{path}: bootloader contract failed: {bad}")

    app_id = find_app_id(data)
    sp, entry = struct.unpack_from("<II", data, 0)
    return {
        "path": path,
        "data": bytes(data),
        "size": len(data),
        "sp": sp,
        "entry": entry,
        "app_id": app_id,
        "sha256": hashlib.sha256(data).hexdigest(),
        "regions": segs,
    }


def resolve_image(arg: str) -> Path:
    p = Path(arg)
    if p.exists():
        return p
    for cand in (Path("build") / f"{arg}_p0_0xb1000.ppf",
                 Path("build") / f"{arg}.ppf",
                 Path("build") / arg):
        if cand.exists():
            return cand
    raise ImageError(f"image {arg!r} not found "
                     f"(tried {arg!r} and build/{arg}_p0_0xb1000.ppf)")


def describe(info: dict) -> None:
    print(f"image:  {info['path']}")
    print(f"size:   {info['size']:#x} bytes (app window only)")
    print(f"SP:     {info['sp']:#010x}   entry: {info['entry']:#x}")
    print(f"app id: {info['app_id']:#010x}  (image CRC32)")
    print(f"sha256: {info['sha256']}")
    print("region: 0x00000000..0x000b0fff  (bootloader not addressed)")


def _usb():
    try:
        import usb.core
        import usb.util
    except ImportError as exc:
        raise FlashError("pyusb is missing (pip install pyusb)") from exc
    return usb.core, usb.util


def open_bootloader():
    usb_core, usb_util = _usb()
    dev = usb_core.find(idVendor=VID, idProduct=BOOT_PID)
    if dev is None:
        raise FlashError(
            "bootloader 16d0:0ea0 not found; put the Play in update mode "
            "(power off, hold the update key/recessed reset sequence, power on)"
        )
    print(f"bootloader: bus {dev.bus} addr {dev.address}")
    try:
        if dev.is_kernel_driver_active(0):
            dev.detach_kernel_driver(0)
    except Exception:
        pass
    dev.set_configuration()
    usb_util.claim_interface(dev, 0)
    return dev


def send_cmd(dev, payload: bytes) -> None:
    pkt = bytes([1, 0]) + struct.pack("<H", len(payload)) + payload
    dev.write(0x02, pkt.ljust(36, b"\x00")[:36], timeout=3000)


def read_resp(dev, timeout_ms: int, expect_opcode: int):
    deadline = time.time() + timeout_ms / 1000.0
    while time.time() < deadline:
        try:
            data = bytes(dev.read(0x81, 36, timeout=500))
        except Exception:
            continue
        if len(data) < 16:
            continue
        plen = struct.unpack_from("<H", data, 2)[0]
        payload = data[4:4 + plen]
        if len(payload) < 12:
            continue
        magic = payload[0]
        status = struct.unpack_from("<I", payload, 4)[0]
        opcode = struct.unpack_from("<I", payload, 8)[0]
        ok = (data[0] == 3 and magic == 0xA0 and status == 0 and
              opcode == expect_opcode)
        print(f"  <- status={status} opcode={opcode} {'OK' if ok else 'BAD'}")
        return ok, payload
    print("  <- no response")
    return False, None


def flash_image(dev, data: bytes) -> None:
    if len(data) != APP_WINDOW:
        raise FlashError(f"internal: image is {len(data):#x}, not {APP_WINDOW:#x}")
    erase_len = (len(data) + SECTOR - 1) & ~(SECTOR - 1)
    if erase_len > APP_WINDOW:
        raise FlashError("internal: erase would leave the app window")

    print(f"erase: base={APP_BASE:#x} length={erase_len:#x}")
    send_cmd(dev, bytes([2, 0, 0x00, 0x02]) +
             struct.pack("<I", APP_BASE) + struct.pack("<I", erase_len))
    ok, _ = read_resp(dev, 60000, expect_opcode=2)
    if not ok:
        raise FlashError("erase failed")

    print(f"init:  start={APP_BASE:#x} size={len(data):#x}")
    send_cmd(dev, bytes([4, 1, 0x00, 0x02]) +
             struct.pack("<I", APP_BASE) + struct.pack("<I", len(data)))
    ok, _ = read_resp(dev, 5000, expect_opcode=4)
    if not ok:
        raise FlashError("write-init failed")

    t0 = time.time()
    sent = 0
    for off in range(0, len(data), CHUNK):
        chunk = data[off:off + CHUNK]
        pkt = bytes([2, 0]) + struct.pack("<H", len(chunk)) + chunk
        pkt = pkt.ljust(36, b"\x00")[:36]
        last_error = None
        for attempt in range(3):
            try:
                if dev.write(0x02, pkt, timeout=30000) == len(pkt):
                    last_error = None
                    break
                last_error = f"short write at {off:#08x}"
            except Exception as exc:
                last_error = f"{off:#08x}: {exc}"
            time.sleep(0.05)
        if last_error:
            raise FlashError(f"data stream broken: {last_error}")
        sent += 1
        if sent % 2048 == 0:
            print(f"  {100.0 * off / len(data):5.1f}%  offset {off:#08x}  "
                  f"({time.time() - t0:.0f}s)")

    print(f"data:  {sent} reports, {len(data)} bytes ({time.time() - t0:.1f}s)")
    print("final: waiting for the bootloader's internal verification")
    ok, _ = read_resp(dev, 240000, expect_opcode=4)
    if not ok:
        raise FlashError("bootloader final verification failed")


def read_42(dev, length: int = 144) -> bytes:
    try:
        return bytes(dev.ctrl_transfer(0xC0, 0x42, 0, 0, length, timeout=2000))
    except Exception as exc:
        hint = ""
        if "Access denied" in str(exc) or "permission" in str(exc).lower():
            hint = ("; the app USB node is not accessible to this user.  Install "
                    "the udev rule with `make flash-permissions`, then replug")
        raise FlashError(f"0x42 debug read failed: {exc}{hint}") from exc


def read_build_id(dev) -> int:
    d = read_42(dev)
    if len(d) < 18:
        raise FlashError(f"0x42 reply too short ({len(d)} bytes)")
    return int.from_bytes(d[14:18], "little")


def read_stage(dev) -> int:
    d = read_42(dev)
    return d[0] if d else 0xFF


def read_flash(dev) -> bytes:
    out = bytearray()
    for i in range(READ_CHUNKS):
        try:
            b = bytes(dev.ctrl_transfer(0xC0, 0x48, i, 0, READ_CHUNK,
                                        timeout=2000))
        except Exception as exc:
            raise FlashError(
                f"read-back 0x48 chunk {i} failed: {exc}; the running app "
                "has no read-back service (flash an image built with this SDK)"
            ) from exc
        if len(b) != READ_CHUNK:
            raise FlashError(f"read-back chunk {i}: {len(b)} bytes, want {READ_CHUNK}")
        out.extend(b)
        if i % 2048 == 0:
            print(f"  read {100.0 * i / READ_CHUNKS:5.1f}%")
    return bytes(out)


def wait_for_app(timeout_s: float):
    usb_core, _ = _usb()
    print(f"Power-cycle the Play now; waiting up to {timeout_s:.0f}s for the app...")
    deadline = time.time() + timeout_s
    last = 0
    while time.time() < deadline:
        for pid in APP_PIDS:
            dev = usb_core.find(idVendor=APP_VID, idProduct=pid)
            if dev is not None:
                print(f"app: bus {dev.bus} addr {dev.address} pid={pid:#06x}")
                return dev, pid
        now = time.time()
        if now - last >= 5:
            last = now
            print(f"  waiting... {deadline - now:.0f}s")
        time.sleep(0.5)
    raise FlashError("the app did not enumerate; power-cycle and run with --no-verify "
                     "to skip read-back")


def verify(dev, info: dict, dump: str | None = None, strict: bool = False) -> None:
    build = read_build_id(dev)
    print(f"app id: {build:#010x} (expected {info['app_id']:#010x})")
    if build != info["app_id"]:
        raise FlashError("the running app id does not match the image")
    print("read back: 0x0..0xb0fff through 0x48")
    back = read_flash(dev)
    got = hashlib.sha256(back).hexdigest()
    print(f"read-back sha256: {got}")
    if dump:
        Path(dump).write_bytes(back)
        print(f"read-back dumped to {dump}")
    want = info["data"]
    if got != info["sha256"]:
        diffs = [i for i in range(len(want)) if back[i] != want[i]]
        print(f"differences: {len(diffs)} byte(s)")
        for i in diffs[:16]:
            print(f"  {i:#08x}: read {back[i]:#04x} expected {want[i]:#04x}")
        if diffs:
            print(f"  first {diffs[0]:#x} last {diffs[-1]:#x}")
        # The app payload is everything through the last non-0xFF byte.  The
        # bootloader can leave stale data in the erased 0xFF tail; that tail
        # is not part of the image and cannot contain code (the reset vector
        # and entry are inside the payload).
        app_end = max((i for i, b in enumerate(want) if b != 0xFF), default=0) + 1
        bad_payload = [i for i in diffs if i < app_end]
        bad_padding = [i for i in diffs if i >= app_end]
        if bad_payload:
            print(f"app payload differs: {len(bad_payload)} byte(s) below {app_end:#x}")
            raise FlashError("read-back app payload does not match the image")
        if bad_padding and strict:
            raise FlashError("read-back padding differs (--strict)")
        if bad_padding:
            print(f"warning: {len(bad_padding)} byte(s) differ in unused 0xFF padding "
                  f"({bad_padding[0]:#x}..{bad_padding[-1]:#x}); app payload is exact")
        print(f"verify: PASS (app id and app payload 0x0..{app_end - 1:#x})")
        return
    print("verify: PASS (app id and full-window SHA-256)")


def run_results(dev, info: dict, timeout_s: float) -> int:
    if "selftest" not in Path(info["path"]).name:
        print("not a selftest image; results read skipped")
        return 0
    stage = read_stage(dev)
    print(f"stage: 0x{stage:02x}")
    cmd = [sys.executable, str(ROOT / "tools" / "selftest_read.py")]
    if stage in (0x40, 0x41):
        print("selftest detected; waiting for the result table")
        cmd += ["--timeout", str(int(timeout_s))]
    else:
        print("stage is not 0x40/0x41; reading one block now (--force)")
        cmd += ["--timeout", "1", "--force"]
    return subprocess.call(cmd, cwd=ROOT)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", help="*.ppf or app name (e.g. selftest)")
    ap.add_argument("--dry-run", action="store_true",
                    help="validate only; never open USB")
    ap.add_argument("--no-verify", action="store_true",
                    help="flash, but do not wait for reboot/read-back")
    ap.add_argument("--verify-only", action="store_true",
                    help="skip flashing; wait for the app, read it back and verify")
    ap.add_argument("--wait", type=float, default=120.0,
                    help="seconds to wait for the app after flashing (default 120)")
    ap.add_argument("--results", choices=("auto", "none"), default="auto",
                    help="auto: read the selftest table when the app is selftest")
    ap.add_argument("--results-timeout", type=float, default=180.0,
                    help="seconds for the selftest result wait (default 180)")
    ap.add_argument("--dump", metavar="PATH",
                    help="write the read-back window to PATH for diffing")
    ap.add_argument("--strict", action="store_true",
                    help="fail on differences in unused 0xFF padding too")
    args = ap.parse_args(argv)

    try:
        path = resolve_image(args.image)
        info = load_image(path)
    except ImageError as exc:
        print(f"REFUSED: {exc}")
        return 1

    describe(info)
    if args.dry_run:
        print("dry-run: image is valid; no USB opened")
        return 0

    if args.verify_only:
        try:
            app, _pid = wait_for_app(args.wait)
            verify(app, info, args.dump, args.strict)
        except FlashError as exc:
            print(f"FAILED: {exc}")
            return 1
        if args.results == "auto":
            return run_results(app, info, args.results_timeout)
        return 0

    try:
        dev = open_bootloader()
        flash_image(dev, info["data"])
        print("flash: PASS (bootloader erased, wrote and verified the app window)")
    except FlashError as exc:
        print(f"FAILED: {exc}")
        return 1

    if args.no_verify:
        print("verify skipped (--no-verify)")
        return 0

    try:
        app, _pid = wait_for_app(args.wait)
        verify(app, info, args.dump, args.strict)
    except FlashError as exc:
        print(f"FAILED: {exc}")
        return 1

    if args.results == "auto":
        return run_results(app, info, args.results_timeout)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
