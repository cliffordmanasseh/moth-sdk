#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build a flashable 0xB1000 PPF from a libplay app binary.

    tools/make_app_image.py build/app.bin app

Pads the binary to the 0xB1000 application window, writes the CRC32 of the
padded image into the app id word at 0x410 (the .app_id section of every
libplay linker script), runs the image-contract checks and packs
build/app_p0_0xb1000.ppf next to the input.
"""
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from image_contract import (APP_ID_OFFSET, WINDOW, app_id_crc,  # noqa: E402
                            report, validate)


def main(argv):
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    src = Path(argv[0]).resolve()
    name = argv[1]
    if not src.exists():
        print(f"FAIL: {src} missing")
        return 1
    app = src.read_bytes()
    if len(app) > WINDOW:
        print(f"FAIL: app {len(app):#x} exceeds {WINDOW:#x}")
        return 1
    if len(app) < APP_ID_OFFSET + 4 or app[APP_ID_OFFSET:APP_ID_OFFSET + 4] != b"\0\0\0\0":
        print(f"FAIL: no empty app id word at {APP_ID_OFFSET:#x}; link the app "
              "with a libplay linker script (play.ld, video.ld or app.ld)")
        return 1
    sp, entry = struct.unpack_from("<II", app, 0)
    data = bytearray(app + b"\xff" * (WINDOW - len(app)))
    app_id = app_id_crc(data)
    data[APP_ID_OFFSET:APP_ID_OFFSET + 4] = struct.pack("<I", app_id)

    padded = src.parent / (name + "_p0_0xb1000.bin")
    ppf = src.parent / (name + "_p0_0xb1000.ppf")
    padded.write_bytes(data)
    result = validate(data)
    report(result)
    if not result["jump"]:
        print("FAIL: padded image does not satisfy the bootloader contract")
        return 1
    subprocess.run([sys.executable, str(ROOT / "tools/ppf.py"), "pack",
                    str(padded), "0x0", str(ppf)], check=True)
    print(f"app={len(app):#x} padded={len(data):#x} SP={sp:#010x} "
          f"entry={entry:#x} app_id=0x{app_id:08X} ppf={ppf}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
