"""Build a compute shader with overlapping case masks and a complete CPU reference."""

import argparse
from pathlib import Path
import struct
import subprocess


TERMS = 80
WIDTH = 4096


def shader():
    lines = [
        "#version 450",
        "layout(local_size_x=64) in;",
        "layout(std430, binding=0) buffer Result { uint y[]; };",
        "void main() {",
        "  uint i = gl_GlobalInvocationID.x;",
        "  uint key = (i * 73u) & 127u;",
        "  uint v = i;",
        "  bool m0 = false;",
    ]
    for j in range(TERMS):
        lines.append(f"  bool m{j + 1} = m{j} || key == {j}u;")
    for j in range(TERMS):
        lines.append(f"  if (m{j + 1}) {{ v = (v ^ {j + 1}u) * 33u; y[i + {WIDTH * (j + 1)}u] = v; }}")
    return "\n".join(lines + ["  y[i] = v;", "}", ""])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    out = parser.parse_args().directory
    out.mkdir(parents=True, exist_ok=True)
    source = out / "masks.comp"
    source.write_text(shader(), encoding="ascii")
    spv = out / "masks.spv"
    subprocess.run(["glslangValidator", "-V", source, "-o", spv], check=True)
    subprocess.run(["spirv-val", spv], check=True)

    buf = bytearray([0x5A]) * (WIDTH * (TERMS + 1) * 4)
    (out / "init.bin").write_bytes(buf)
    for i in range(WIDTH):
        v = i
        for j in range((i * 73) & 127, TERMS):
            v = ((v ^ (j + 1)) * 33) & 0xFFFFFFFF
            struct.pack_into("<I", buf, 4 * (i + WIDTH * (j + 1)), v)
        struct.pack_into("<I", buf, 4 * i, v)
    (out / "expected.bin").write_bytes(buf)


if __name__ == "__main__":
    main()
