"""Generate synthetic inputs for a captured ice_plane-a fragment shader.

In a fresh directory, with glslangValidator and spirv-val on PATH, run

    python3 "$REPO/tools/fixtures/fsrun_ice.py"
    . ./env.sh
    FSRUN_DUMP=ice.raw "$FSRUN" "$DRIVER" "$ICE_SPV" 128 72 1 97 100 98 98 100

Supply the fragment SPIR-V separately. The generator overwrites vs.spv, env.sh,
frame.bin, globals.bin, count.bin and pixels.bin in the current directory.

The shader increments counters in binding 20 and appends packed coordinates to
binding 21. At 128x72, one fullscreen draw can append 64x36 words. Keep the total
at or below 910 draws per process, including passes and streamed runs, unless
resetting the counter. FSRUN_RT=all reads the five colour targets only.
"""

from pathlib import Path
import struct
import subprocess


ENV = """\
export FSRUN_ROBUST=1 FSRUN_ROBUST_IMAGE=1 FSRUN_VS=vs.spv FSRUN_TEX_SIZE=128x72 FSRUN_TEX_SIZE_b14=64x36
export FSRUN_NEAREST_b2=1 FSRUN_NEAREST_b7=1 FSRUN_SHADOW_b8=1 FSRUN_TEX_FORMAT_b11=126 FSRUN_TEX_FORMAT_b14=100 FSRUN_TEX_MODE_b14=2 FSRUN_TEX_FORMAT_b15=37 FSRUN_TEX_FORMAT_b19=37
export FSRUN_UBO_s1b0=frame.bin FSRUN_UBO_s0b9=globals.bin FSRUN_SSBO_s0b20=count.bin FSRUN_SSBO_s0b21=pixels.bin
export FSRUN_RT=all FSRUN_CCLEAR=1
"""


def generate(folder):
    vertex = Path(__file__).with_suffix(".vert")
    output = folder / "vs.spv"
    subprocess.run(["glslangValidator", "-V", vertex, "-o", output], check=True)
    subprocess.run(["spirv-val", output], check=True)

    identity = [float(i % 5 == 0) for i in range(16)]
    globals_data = bytearray(256)
    for member in range(2, 11):
        size = (64, 36) if member == 5 else (128, 72)
        struct.pack_into("<2I", globals_data, 8 * (member - 1), *size)
    struct.pack_into("<16f", globals_data, 80, *identity)
    (folder / "globals.bin").write_bytes(globals_data)

    frame = bytearray(8192)
    for i in range(8):
        struct.pack_into("<4f", frame, 16 * i, 0.53, 0.26, 0.58, 0.06)
    for view in range(5):
        for matrix in range(12):
            struct.pack_into("<16f", frame, 224 + 784 * view + 64 * matrix, *identity)
    (folder / "frame.bin").write_bytes(frame)
    (folder / "count.bin").write_bytes(bytes(128))
    (folder / "pixels.bin").write_bytes(bytes(8 * 1024 * 1024))
    (folder / "env.sh").write_bytes(ENV.encode("ascii"))


if __name__ == "__main__":
    generate(Path.cwd())
