"""Make synthetic inputs for the high-volume 0-04ac1e7f.spv vertex capture.

SHA-256 of the local shader:
204a0d36ce4cd1ed67ae272ca504e744ff7a616a310bfe83b1f2e64d72aeb90b
Use fsrun_position.frag with FSRUN_VS_SHARED=1, FSRUN_ROBUST=1,
FSRUN_VERTEX_COMPONENTS=4 and FSRUN_VERTICES=196608 at 128x128 RGBA8.

With --varying also write vary.bin for these local captures and fsrun_position_vary.frag:
0-0cc6fc7e.spv       b6a5791b06ce0dda9a71235a35c065add22e7c1be7318604bad9c60e3f6a6794
0-10882cc5.spv -DLIT fdb8346f636b27569869bddd6ad5e76598ff2fb1198131ad3bc3de092ceb9f88
Use FSRUN_VERTEX_COMPONENTS=4,4,1,1,1,1,1,1,2 and FSRUN_CCLEAR=1.
"""
import argparse
import struct
from pathlib import Path


def generate(folder, varying=False):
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
    if varying:
        extended = bytearray()
        for x, y, z, w in struct.iter_unpack("<4f", vertices):
            u, v = x * 0.5, y * 0.5
            extended.extend(struct.pack("<4f4f24x2f", x, y, z, w,
                                        u, v, 1, 0.25, u + 0.5, v + 0.5))
        (folder / "vary.bin").write_bytes(extended * 16)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--varying", action="store_true")
    args = parser.parse_args()
    generate(args.out, args.varying)
