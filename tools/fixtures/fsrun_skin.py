"""Make synthetic vertex and UBO inputs for two local vertex captures.

0-39245cd5.spv (skin)   09a4f4785d52f07b7242eff4b3fa7631e612e43ef4c5bc0855a7543b6c837384
0-c6d2c1aa.spv (rigid)  39202f0c301e6097c7927c6a248c5ef01121dfc7349427bcef3668bb7f7003c0
Use fsrun_skin.frag at 128x128 RGBA8, FSRUN_VS_SHARED=1, FSRUN_ROBUST=1,
FSRUN_CCLEAR=1, FSRUN_VERTEX_COMPONENTS=4,1,1,1,4,1,u4 and FSRUN_VERTICES=196608.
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

    bones = bytearray(65536)
    for i in range(128):
        struct.pack_into("<12f", bones, i * 48, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, (i % 16) / 64)
    (folder / "b5.bin").write_bytes(bones)

    vertices = bytearray()
    for i in range(64 * 64):
        x, y, z = (i % 64 - 32) / 32, (i // 64 - 32) / 32, (i % 47) / 64
        indices = [(i + j * 7) % 128 for j in range(4)]
        for dx, dy in ((0, 0), (0.021, 0), (0, 0.021)):
            vertices.extend(struct.pack("<12f4I", x + dx, y + dy, z, 1, 0, 0, 0,
                                        0.5, 0.25, 0.125, 0.125, 0, *indices))
    (folder / "mesh.bin").write_bytes(vertices * 16)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    generate(parser.parse_args().out)
