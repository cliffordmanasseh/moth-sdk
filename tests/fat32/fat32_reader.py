# SPDX-License-Identifier: MIT
"""Read-only FAT32 file reader for the host FAT32 tests.

Independent of libplay/src/fat32.c: the verify scripts use it to read back
what the C code wrote.  It handles an MBR image with one FAT32 partition,
8.3 and long names, and subdirectories.
"""
from __future__ import annotations

import struct
from pathlib import Path


class Fat32:
    def __init__(self, image: Path):
        self.f = Path(image).open("rb")
        mbr = self.f.read(512)
        if mbr[510:512] != b"\x55\xaa":
            self.f.close()
            raise ValueError("not an MBR image")
        part = struct.unpack_from("<I", mbr, 446 + 8)[0] * 512
        self.f.seek(part)
        bpb = self.f.read(512)
        bps = struct.unpack_from("<H", bpb, 11)[0]
        spc = bpb[13]
        reserved = struct.unpack_from("<H", bpb, 14)[0]
        nfats = bpb[16]
        fat_sz = struct.unpack_from("<I", bpb, 36)[0]
        self.root_cluster = struct.unpack_from("<I", bpb, 44)[0]
        self.fat_off = part + reserved * bps
        self.data_off = part + (reserved + nfats * fat_sz) * bps
        self.cluster_size = spc * bps

    def close(self):
        self.f.close()

    def _fat(self, cluster: int) -> int:
        self.f.seek(self.fat_off + cluster * 4)
        return struct.unpack("<I", self.f.read(4))[0] & 0x0FFFFFFF

    def _chain(self, cluster: int):
        seen = set()
        while 2 <= cluster < 0x0FFFFFF8 and cluster not in seen:
            seen.add(cluster)
            yield cluster
            cluster = self._fat(cluster)

    def _read_cluster(self, cluster: int) -> bytes:
        self.f.seek(self.data_off + (cluster - 2) * self.cluster_size)
        return self.f.read(self.cluster_size)

    def _entries(self, cluster: int):
        """Yield (name, attr, first_cluster, size) for a directory."""
        lfn = {}
        for c in self._chain(cluster):
            data = self._read_cluster(c)
            for off in range(0, len(data), 32):
                e = data[off:off + 32]
                if not e or e[0] == 0:
                    return
                if e[0] == 0xE5:
                    lfn.clear()
                    continue
                attr = e[11]
                if attr & 0x0F == 0x0F:
                    raw = e[1:11] + e[14:26] + e[28:32]
                    lfn[e[0] & 0x1F] = raw.decode("utf-16le", errors="ignore")
                    continue
                short = e[0:8].decode("latin-1").rstrip()
                ext = e[8:11].decode("latin-1").rstrip()
                full = short + ("." + ext if ext else "")
                if lfn:
                    long = "".join(lfn[k] for k in sorted(lfn))
                    long = long.split("\0", 1)[0]
                    if long:
                        full = long
                    lfn.clear()
                hi = struct.unpack_from("<H", e, 20)[0]
                lo = struct.unpack_from("<H", e, 26)[0]
                size = struct.unpack_from("<I", e, 28)[0]
                yield full, attr, (hi << 16) | lo, size

    def _find(self, path: str):
        parts = [p for p in path.replace("\\", "/").split("/") if p]
        cluster = self.root_cluster
        found = None
        for i, part in enumerate(parts):
            found = None
            for entry in self._entries(cluster):
                if entry[0].upper() == part.upper():
                    found = entry
                    break
            if found is None:
                raise FileNotFoundError(path)
            if i + 1 < len(parts):
                if not (found[1] & 0x10):
                    raise NotADirectoryError("/".join(parts[:i + 1]))
                cluster = found[2]
        if found is None:
            raise FileNotFoundError(path)
        return found

    def read_file(self, path: str) -> bytes:
        _name, _attr, first, size = self._find(path)
        data = bytearray()
        for cl in self._chain(first):
            data += self._read_cluster(cl)
        return bytes(data[:size])
