"""Build synthetic fullscreen inputs for terrain_editing_floor-a.spv.

    python3 -B tools/fixtures/fsrun_floor.py out
    cp tools/work/tg/fspv/terrain_editing_floor-a.spv out/
    cd out
    . ./env.sh
    FSRUN_DUMP=stone.raw vulkan_fsrun "$DRIVER" terrain_editing_floor-a.spv 256 144 1 101
    FSRUN_UBO_s1b0=frame0.bin FSRUN_UBO_s0b9=dirt.bin FSRUN_DUMP=dirt.raw \
        vulkan_fsrun "$DRIVER" terrain_editing_floor-a.spv 256 144 1 101

The original fragment shader packs a normal and material into R32G32_UINT.
Use either theme with either path material. The synthetic textures use
fsrun's linear clamp sampler and only mip zero.
"""
import argparse
from pathlib import Path
import struct
import subprocess


def generate(folder):
    folder.mkdir(parents=True, exist_ok=True)
    vs = folder / "floor.vert.spv"
    subprocess.run(["glslangValidator", "-V", Path(__file__).with_suffix(".vert"), "-o", vs],
                   check=True)
    subprocess.run(["spirv-val", vs], check=True)
    # Keep map UV = xz / 130 + 0.5 in bounds. Detail UV ranges from
    # 0.08 * xz to 0.24 * xz, so the 4x4 patch also spans the fine textures.
    (folder / "patch.bin").write_bytes(struct.pack("<4f", 0.05, 0.05, 4, 4) * 3)
    for theme in (0, 4):
        frame = bytearray(224 + 5 * 784)
        struct.pack_into("<I", frame, 140, theme)
        (folder / f"frame{theme}.bin").write_bytes(frame)

    colors = bytearray(592)
    struct.pack_into("<8f", colors, 288, 0.09, 0.19, 0.05, 1, 0.23, 0.31, 0.08, 1)
    (folder / "colors.bin").write_bytes(colors)
    side = 128
    for name, enabled in (("dirt", 0), ("stone", 1)):
        # The cobblestone flag follows fourteen uint2 dimensions.
        params = bytearray(144)
        for offset in (4, *range(16, 120, 8), 128):
            struct.pack_into("<2I", params, offset, side, side)
        struct.pack_into("<i", params, 120, enabled)
        (folder / f"{name}.bin").write_bytes(params)

    env = [
        "export FSRUN_ROBUST=1 FSRUN_ROBUST_IMAGE=1 FSRUN_VS=floor.vert.spv",
        "export FSRUN_VERTEX_FILE=patch.bin FSRUN_VERTEX_COMPONENTS=4",
        "export FSRUN_UBO_s0b9=stone.bin FSRUN_UBO_s0b10=colors.bin FSRUN_UBO_s1b0=frame4.bin",
        f"export FSRUN_TEX_SIZE={side}x{side}",
    ]
    for b in (11, 13, 14, 15, 17, 20, 21, 22, 23, 24, 25):
        # Exact input bytes on all platforms, including the mask channels.
        pixels = bytearray()
        for y in range(side):
            for x in range(side):
                r = (29*x + 47*y + 17*b) % 256
                g = (113*x + 83*y + 43*b) % 256
                blue = (73*x + 31*y + 53*b) % 256
                pixels.extend((r, g, blue, 255))
        (folder / f"tex{b}.bin").write_bytes(pixels)
        env.append(f"export FSRUN_TEX_FORMAT_s0b{b}=37 FSRUN_TEX_FILE_s0b{b}=tex{b}.bin")
    (folder / "env.sh").write_bytes(("\n".join(env) + "\n").encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", nargs="?", default=Path.cwd(), type=Path)
    generate(parser.parse_args().out)
