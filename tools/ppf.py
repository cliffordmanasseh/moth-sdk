#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""ppf.py -- .ppf (Intel HEX) packer and inspector for Play firmware images.

A .ppf file is a plain Intel HEX file (CRLF terminated, 16 data bytes per
record).  `pack` writes a raw binary out as a flashable .ppf; `info` lists
the address regions a .ppf contains.

  pack   <bin> <base_hex_addr> <out.ppf>
  info   <file.ppf>
"""
import os
import sys


# ---------------------------------------------------------------- hex parsing
def hex_records(path):
    """Yield (type, addr, data) for every record in an Intel HEX file."""
    with open(path, "r", errors="replace") as fh:
        for lineno, line in enumerate(fh, 1):
            line = line.strip()
            if not line:
                continue
            if not line.startswith(":"):
                raise ValueError(f"{path}:{lineno}: not a hex record: {line[:20]!r}")
            raw = bytes.fromhex(line[1:])
            n, addr, rectype = raw[0], (raw[1] << 8) | raw[2], raw[3]
            data = raw[4:4 + n]
            if len(data) != n:
                raise ValueError(f"{path}:{lineno}: short record")
            if (sum(raw) & 0xFF) != 0:
                raise ValueError(f"{path}:{lineno}: bad checksum")
            yield rectype, addr, data


def hex_to_mem(path):
    """Return (dict addr->byte, start_linear_address or None)."""
    mem = {}
    ext = 0
    start = None
    for rectype, addr, data in hex_records(path):
        if rectype == 0x00:
            for i, b in enumerate(data):
                mem[ext + addr + i] = b
        elif rectype == 0x01:
            pass
        elif rectype == 0x02:                      # extended segment address
            ext = int.from_bytes(data, "big") << 4
        elif rectype == 0x04:                      # extended linear address
            ext = int.from_bytes(data, "big") << 16
        elif rectype == 0x05:                      # start linear address
            start = int.from_bytes(data, "big")
        else:
            raise ValueError(f"unknown record type {rectype:#x}")
    return mem, start


def segments(mem):
    """Collapse a sparse byte map into a list of (start, end_inclusive)."""
    addrs = sorted(mem)
    if not addrs:
        return []
    segs, seg_start, prev = [], addrs[0], addrs[0]
    for a in addrs[1:]:
        if a != prev + 1:
            segs.append((seg_start, prev))
            seg_start = a
        prev = a
    segs.append((seg_start, prev))
    return segs


# ---------------------------------------------------------------- hex writing
def rec(rectype, addr, data):
    body = bytes([len(data), (addr >> 8) & 0xFF, addr & 0xFF, rectype]) + bytes(data)
    return (":" + (body + bytes([(-sum(body)) & 0xFF])).hex().upper()).encode() + b"\r\n"


def mem_to_hex(mem, record=16, start=None):
    """Serialise {addr: byte} as Intel HEX with ELA records as needed.

    Addresses below 0x10000 are written without a type-04 extended linear
    address record (the upper address bits start at zero); every higher
    64 KiB page is preceded by one.
    """
    out = []
    for a, b in segments(mem):
        off = a
        while off <= b:
            page = off & 0xFFFF0000
            if page:
                # Extended Linear Address carries the upper 16 bits of the
                # 32-bit address, big-endian (hex_to_mem does << 16).
                out.append(rec(0x04, 0, [(page >> 24) & 0xFF, (page >> 16) & 0xFF]))
            while off <= b and (off & 0xFFFF0000) == page:
                length = min(record, 0x10000 - (off & 0xFFFF), b - off + 1)
                chunk = [mem[off + i] for i in range(length)]
                out.append(rec(0x00, off & 0xFFFF, chunk))
                off += length
    if start is not None:
        out.append(rec(0x05, 0, [(start >> 24) & 0xFF, (start >> 16) & 0xFF,
                                 (start >> 8) & 0xFF, start & 0xFF]))
    out.append(rec(0x01, 0, []))
    return b"".join(out)


# ---------------------------------------------------------------- commands
def cmd_info(path):
    mem, start = hex_to_mem(path)
    print(f"{path}: {os.path.getsize(path)} bytes of hex")
    print(f"  start linear address: {start and hex(start)}")
    for i, (a, b) in enumerate(segments(mem)):
        print(f"  region {i}: {a:#010x} .. {b:#010x}  ({b - a + 1} bytes)")
    print(f"  total bytes: {len(mem)}")


def cmd_pack(binpath, base, outpath, record=16):
    data = open(binpath, "rb").read()
    base = int(base, 0)
    mem = {base + i: b for i, b in enumerate(data)}
    # The type-05 start address is the reset vector (vector table word 1).
    start = None
    if len(data) >= 8:
        start = int.from_bytes(data[4:8], "little")
    with open(outpath, "wb") as fh:
        fh.write(mem_to_hex(mem, record=record, start=start))
    print(f"packed {len(data)} bytes @ {base:#x} -> {outpath} "
          f"({os.path.getsize(outpath)} bytes, entry={start and hex(start)})")


if __name__ == "__main__":
    args = sys.argv[1:]
    if len(args) == 2 and args[0] == "info":
        cmd_info(args[1])
    elif len(args) == 4 and args[0] == "pack":
        cmd_pack(args[1], args[2], args[3])
    else:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
