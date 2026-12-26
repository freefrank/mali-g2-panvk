"""Write little-endian UBO inputs and 8x8 RGBA32F references for fsrun_indexed."""
import struct
from pathlib import Path


def generate(folder):
    data = bytearray()
    for index in range(3):
        data.extend(struct.pack("<4f", -1, -2, -3, -4))
        for col in range(4):
            rgb = [1 + (index * 53 + col * 31 + c * 73) % 251 for c in range(3)]
            data.extend(struct.pack("<4f", *rgb, -4096))
    (folder / "data.bin").write_bytes(data)

    refs = folder / "ref"
    refs.mkdir(exist_ok=True)
    # Probe 32-bit byte offsets that wrap at column 0 or column 1.
    wrap = (1 << 32) // 80
    for index in (0, 1, 2, wrap, 2 * wrap):
        (folder / f"idx{index}.bin").write_bytes(struct.pack("<I", index))
        bounds = (240, 156, 152, 148, 144, 96) if index == 1 else (240,)
        for bound in bounds:
            rgb = [0.0] * 3
            for col in range(4):
                base = (80 * index + 16 + 16 * col) & 0xffffffff
                for c in range(3):
                    offset = base + 4 * c
                    if offset + 4 <= bound:
                        rgb[c] += (1 << col) * struct.unpack_from("<f", data, offset)[0]
            pixel = struct.pack("<4f", *rgb, index + 1)
            (refs / f"{index}-{bound}.raw").write_bytes(pixel * 64)


if __name__ == "__main__":
    generate(Path.cwd())
