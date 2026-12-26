#!/usr/bin/env python3
"""Turn a MiniEngine ExportToFile dump (R10G10B10A2) into a PNG."""
import struct, sys, zlib


def convert(data):
    fmt, pitch, w, h = struct.unpack_from("<4I", data)
    if fmt != 24:
        raise SystemExit(f"unexpected DXGI format {fmt}")
    rows = []
    for y in range(h):
        px = struct.unpack_from(f"<{w}I", data, 16 + y * pitch)
        rows.append(b"\0" + bytes(c for p in px for c in (p >> 2 & 255, p >> 12 & 255, p >> 22 & 255)))
    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", w, h, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(b"".join(rows), 6)) + chunk(b"IEND", b""))


if __name__ == "__main__":
    with open(sys.argv[1], "rb") as f:
        png = convert(f.read())
    with open(sys.argv[2], "wb") as f:
        f.write(png)
