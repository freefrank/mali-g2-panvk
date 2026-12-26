"""Generate synthetic UBOs for the loop-header fragment replay (4-150da408.spv).

Use 64x64, eight RGBA16F attachments and FSRUN_RT=all. Bind coeff.bin,
params.bin, entries{0,1,4,8}.bin and scale.bin at b1, b3, b4 and b18.
The original shader is local to the capture. Its SHA-256 is
cf5b5f8c08a911bf12f44224e64edb30653e0d91606646911cde8543feefa44f.
"""
import argparse
from pathlib import Path
import struct


def write(out):
    out.mkdir(exist_ok=True, parents=True)
    (out / "scale.bin").write_bytes(struct.pack("<4f", 1, 1, 0, 0) + bytes(1024))
    (out / "params.bin").write_bytes(struct.pack("<8f", 0, 0, 1, 0, 0, 1 / 64, 0, 0) + bytes(224))
    coeff = bytearray(65536)
    struct.pack_into("<4I", coeff, 24, 7288, 1608, 1864, 1720)
    (out / "coeff.bin").write_bytes(coeff)
    # b4 holds the entry list, constants, then the active count at byte 832.
    for count in (0, 1, 4, 8):
        buf = bytearray(65536)
        for i in range(count):
            struct.pack_into("<4I", buf, i * 16, i % 4 + 1, 0, 0, 0)
        for i in range(12, 52):
            struct.pack_into("<4f", buf, i * 16, 0.25, 0.5, 0.75, 1)
        struct.pack_into("<I", buf, 52 * 16, count)
        (out / f"entries{count}.bin").write_bytes(buf)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    write(parser.parse_args().out)
