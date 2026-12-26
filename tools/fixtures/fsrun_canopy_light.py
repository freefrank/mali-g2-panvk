"""Build synthetic inputs for deferred_canopy_light_sun_sky-a.spv.

The local capture has SHA-256
222611643e15551f22e7542fe9884f27427637ca1924a29cef6655ca1c01f6fe.
Generate into a directory, cd there, then run

    . ./env.sh
    FSRUN_RT=all FSRUN_DUMP=both.bin vulkan_fsrun "$DRIVER" "$SPV" 256 144 1 97 97

RT0 contains RGB lighting with zero alpha. The shader writes zero to RT1.
Override FSRUN_SSBO_b22=unlit.bin to isolate the lantern contribution.
"""
import argparse
from pathlib import Path
from struct import pack, pack_into


W, H = 256, 144
# The three half-resolution taps include +1 in x or y. Pad each atlas
# slice separately so even the last pixel stays inside its own slice.
HW, HH = W // 2 + 1, H // 2 + 1


def constants(out):
    frame = bytearray(224 + 5 * 784)
    pack_into("<4f", frame, 0, 2.0, 1.8, 1.5, 1.0)
    pack_into("<I", frame, 128, 17)
    pack_into("<3If", frame, 144, W, H, 3, 0.375)
    # Row-major, multiplied on the left by a row vector. Swapping z and
    # w is its own inverse and reconstructs positive view z = 1 / depth.
    identity = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)
    project = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0)
    shadow = (0.35, 0, 0, 0, 0, 0.35, 0, 0, 0, 0, 0.24, 0, 0, 0, 0, 1)
    for slot in (1, 2, 3):
        pack_into("<16f", frame, 224 + slot * 64, *project)
    for slot in (4, 5):
        pack_into("<16f", frame, 224 + slot * 64, *identity)
    pack_into("<16f", frame, 224 + 2 * 784 + 5 * 64, *identity)
    pack_into("<16f", frame, 224 + 2 * 784 + 6 * 64, *shadow)
    (out / "frame.bin").write_bytes(frame)

    params = bytearray(128)
    pack_into("<7I", params, 0, W, H, W, H, 1, W, H)
    pack_into("<2I", params, 32, HW, HH)
    pack_into("<2I", params, 52, 256, 256)
    pack_into("<2I", params, 100, HW * 3, HH)
    (out / "globals.bin").write_bytes(params)
    colors = bytearray(592)
    pack_into("<4f", colors, 176, 0.35, 0.28, 0.19, 1)
    (out / "colors.bin").write_bytes(colors)
    offsets = bytearray(512 * 16)
    for parity in range(4):
        for i, (x, y) in enumerate(((0, 0), (1, 0), (0, 1))):
            pack_into("<2i", offsets, (parity * 16 + i) * 16, x, y)
    (out / "offsets.bin").write_bytes(offsets)

    # One complete LanternBuf. Keep its count well below the 32-light cap.
    lights = bytearray(656)
    (out / "unlit.bin").write_bytes(lights)
    positions = ((-0.85, 1.7, 1.35, 1.1), (1.1, 1.55, 1.5, 0.9), (0.2, 2.1, 1.4, 0.7))
    for i, light in enumerate(positions):
        pack_into("<4f", lights, i * 16, *light)
        pack_into("<I", lights, 512 + 4 * i, i)
    pack_into("<I", lights, 640, len(positions))
    (out / "lights.bin").write_bytes(lights)


def write(out):
    out.mkdir(exist_ok=True, parents=True)
    constants(out)
    env = [
        "export FSRUN_ROBUST=1 FSRUN_ROBUST_IMAGE=1",
        # The shader computes its own shadow test from an ordinary depth fetch.
        "export FSRUN_NEAREST_b2=1 FSRUN_NEAREST_b7=1 FSRUN_SHADOW_b7=0",
        "export FSRUN_UBO_b0=frame.bin FSRUN_UBO_b9=globals.bin",
        "export FSRUN_UBO_b20=colors.bin FSRUN_UBO_b21=offsets.bin",
        "export FSRUN_SSBO_b22=lights.bin FSRUN_FIRST_LAYER_b23=1",
    ]

    def texture(binding, fmt, width, height, layout, texel):
        filename = f"tex{binding}.bin"
        (out / filename).write_bytes(b"".join(
            pack("<" + layout, *texel(x, y)) for y in range(height) for x in range(width)
        ))
        env.append(f"export FSRUN_TEX_FILE_b{binding}={filename} FSRUN_TEX_FORMAT_b{binding}={fmt} "
                   f"FSRUN_TEX_SIZE_b{binding}={width}x{height}")

    def gbuffer(x, y):
        # Two little-endian uints: encoded normal / nonzero seed, albedo / thickness.
        return (96 + x // 4, 171 + y // 5, 230, 1 + (x ^ y) % 255,
                64 + x // 2, 86 + y, 52 + (x ^ y) // 3, 14 + (x + y) % 40)

    def emissive(x, y):
        # RGB9E5 bits read as uint, shared exponent 13.
        return ((13 << 27) | (32 << 18) | ((y + 8) << 9) | (x + 8),)

    def depth(x, y):
        return (0.50 + x / 2048 + y / 4096 + ((x // 32) ^ (y // 32)) % 2 / 32,)

    def indirect(x, y):
        gain = (0.25, 0.35, 0.18)[x // HW] + (x % HW + y) / 2048
        return gain, 0.05 * gain, 0.25 * gain, 0.35 * gain

    texture(10, 101, W, H, "8B", gbuffer)
    texture(11, 98, W, H, "I", emissive)
    texture(12, 100, W, H, "f", depth)
    texture(13, 100, HW, HH, "f", lambda x, y: depth(2 * x, 2 * y))
    texture(15, 37, 256, 256, "4B", lambda x, y: ((x * 73 + y * 31) % 256,
                                                  (x * 29 ^ y * 91) % 256, x, y))
    texture(23, 126, W, W, "f", lambda x, y: (0.34 + (x ^ y) / 1024,))
    texture(24, 97, HW * 3, HH, "4e", indirect)
    (out / "env.sh").write_bytes(("\n".join(env) + "\n").encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    write(parser.parse_args().out)
