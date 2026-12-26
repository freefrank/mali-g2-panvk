"""Generate a fullscreen or two-layer grid VS and inputs for the captured grass fragment modules.

    python3 -B tools/fixtures/fsrun_grass.py out
    cp tools/work/tg/fspv/{grass-a,grass_lod1-a}.spv out/
    cd out
    . ./env.sh
    FSRUN_DUMP=near.bin vulkan_fsrun "$DRIVER" grass-a.spv 256 144 1 101
    FSRUN_VERTEX_FILE=cut90.bin FSRUN_UBO_s1b0=frame4.bin FSRUN_DUMP=far.bin \
        vulkan_fsrun "$DRIVER" grass_lod1-a.spv 256 144 1 101

Use cut0.bin, cut50.bin or cut90.bin with either frame0.bin or frame4.bin.
FSRUN_CCLEAR=1 leaves the left half clear. The discard fractions refer to the
right half. The output is R32G32_UINT. This isolates the original fragment
stage and does not reproduce the captured indirect draws or depth/stencil.
"""
import argparse
from pathlib import Path
import struct
import subprocess


def generate(folder, grid=None):
    vertices = 3
    defines = []
    if grid is not None:
        x, y = grid
        vertices = 12 * x * y
        if min(x, y) < 1 or vertices * 32 > 0xffffffff:
            raise ValueError("Grid needs positive dimensions and a vertex file under 4 GiB")
        defines = [f"-DGRID_X={x}", f"-DGRID_Y={y}"]
    folder.mkdir(parents=True, exist_ok=True)
    vs = folder / "grass.vert.spv"
    subprocess.run(["glslangValidator", "-V", *defines, Path(__file__).with_suffix(".vert"), "-o", vs],
                   check=True)
    subprocess.run(["spirv-val", vs], check=True)

    # Both shaders discard where abs(C9.x / C9.z) < mix(-0.8, 1, C7.y)
    # at C8 = 1. The fullscreen VS makes the ratio the normalized pixel y.
    for percent in (0, 50, 90):
        height = (percent / 100 + 0.8) / 1.8
        vertex = struct.pack("<8f", height, 1, 1.5, 2, 0.42, 0.68, 0.23, 0.8)
        with (folder / f"cut{percent}.bin").open("wb") as stream:
            for i in range(0, vertices, 32768):
                stream.write(vertex * min(vertices - i, 32768))

    # current_view_index = 0, view_to_world = identity, glade_theme_id = 0 or 4.
    (folder / "globals.bin").write_bytes(bytes(32))
    frame = bytearray(224 + 5 * 784)
    struct.pack_into("<16f", frame, 224 + 320, *(i % 5 == 0 for i in range(16)))
    for theme in (0, 4):
        struct.pack_into("<I", frame, 140, theme)
        (folder / f"frame{theme}.bin").write_bytes(frame)

    extra = f"export FSRUN_DEPTH=1 FSRUN_VERTICES={vertices}\n" if grid else ""
    (folder / "env.sh").write_bytes(
        b"export FSRUN_ROBUST=1 FSRUN_CCLEAR=1 FSRUN_VS=grass.vert.spv\n"
        b"export FSRUN_VERTEX_FILE=cut50.bin FSRUN_VERTEX_COMPONENTS=4,4\n"
        b"export FSRUN_UBO_s0b9=globals.bin FSRUN_UBO_s1b0=frame0.bin\n" + extra.encode())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", nargs="?", default=Path.cwd(), type=Path)
    parser.add_argument("--grid", type=int, nargs=2, metavar=("X", "Y"),
                        help="draw two layers of X by Y cells with depth testing")
    args = parser.parse_args()
    try:
        generate(args.out, args.grid)
    except ValueError as exc:
        parser.error(str(exc))
