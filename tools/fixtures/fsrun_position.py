"""Make synthetic inputs for the high-volume 0-04ac1e7f.spv vertex capture.

SHA-256 of the local shader:
204a0d36ce4cd1ed67ae272ca504e744ff7a616a310bfe83b1f2e64d72aeb90b
Use fsrun_position.frag with FSRUN_VS_SHARED=1, FSRUN_ROBUST=1,
FSRUN_VERTEX_COMPONENTS=4 and FSRUN_VERTICES=196608 at 128x128 RGBA8.
"""
import argparse
import struct
from pathlib import Path


def generate(folder):
    folder.mkdir(exist_ok=True, parents=True)
    identity = struct.pack("<16f", *(float(i % 5 == 0) for i in range(16)))
    for binding, offsets in ((4, (0, 7)), (7, (0,))):
        buf = bytearray(256)
        for row in offsets:
            buf[row * 16:row * 16 + len(identity)] = identity
        (folder / f"b{binding}.bin").write_bytes(buf)

    # One small triangle per 2x2 pixel cell. Vary depth to check the transform.
    vertices = bytearray()
    for i in range(64 * 64):
        x, y, z = (i % 64 - 32) / 32, (i // 64 - 32) / 32, (i % 47) / 64
        for dx, dy in ((0, 0), (0.021, 0), (0, 0.021)):
            vertices.extend(struct.pack("<4f", x + dx, y + dy, z, 1))
    (folder / "top.bin").write_bytes(vertices * 16)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    generate(parser.parse_args().out)
