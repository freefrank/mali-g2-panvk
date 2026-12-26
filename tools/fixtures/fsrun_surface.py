"""Build fullscreen vertex stages and synthetic data for two fsrun surface layouts."""
from pathlib import Path
import struct
import subprocess


def generate(folder):
    vertex = Path(__file__).with_suffix(".vert")
    for name, defines in (("canopy", ["-DLEAF"]), ("trunk", [])):
        output = folder / f"{name}.vert.spv"
        subprocess.run(["glslangValidator", "-V", *defines, vertex, "-o", output],
                       check=True)
        subprocess.run(["spirv-val", output], check=True)

    # Keep material parameters as attributes so the compiler cannot fold them.
    # The canopy stage also converts scale to an integer at location 8.
    for name, scale in (("args.bin", .72), ("args-bloom.bin", 1.0)):
        vertex_data = struct.pack("<8f", .85, scale, 713, 319, .2, .3, .9, 17)
        (folder / name).write_bytes(vertex_data * 3)
    frame = bytearray(8192)
    identity = [float(i % 5 == 0) for i in range(16)]
    for j in range(7):
        struct.pack_into("<16f", frame, 224 + j * 64, *identity)
    struct.pack_into("<If", frame, 152, 1, .5)
    (folder / "frame.bin").write_bytes(frame)
    (folder / "zero.bin").write_bytes(bytes(128))


if __name__ == "__main__":
    generate(Path.cwd())
