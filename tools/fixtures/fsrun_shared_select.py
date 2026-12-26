"""Generate direct and side-effecting shared-load cases in the output directory.

From that directory, run for each name in select, write and alias:
FSRUN_TEX_FORMAT_b0=100 FSRUN_DUMP=actual "$FSRUN" "$ICD" "$name.spv" 64 32 1
cmp actual "$name.bin"
"""

import argparse
from pathlib import Path
import struct
import subprocess


def left(x, y):
    return ((x ^ (x >> 1) ^ y) & 1) == 0


def reference(name):
    out = bytearray()
    for y in range(32):
        for x in range(64):
            a = (7 * x + y) % 128
            b = (13 * x + 3 * y + 63) % 128
            i = a if left(x, y) else b
            if name == "alias":
                i = a ^ (i >> 1)
            magnitude = 64 * y + i // 2 + 1
            value = -magnitude if i % 2 else magnitude
            neighbor = (x + 1) % 64
            if name == "write" and left(neighbor, y):
                value += neighbor + 1
            out.extend(struct.pack("<f", value))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    shader = Path(__file__).with_suffix(".comp")
    for name, defines in (("select", []), ("write", ["-DTEST_WRITE"]), ("alias", ["-DTEST_ALIAS"])):
        path = args.out / (name + ".spv")
        subprocess.run(["glslangValidator", "-V", "-Os", *defines, shader, "-o", path], check=True)
        subprocess.run(["spirv-val", path], check=True)
        path.with_suffix(".bin").write_bytes(reference(name))


if __name__ == "__main__":
    main()
