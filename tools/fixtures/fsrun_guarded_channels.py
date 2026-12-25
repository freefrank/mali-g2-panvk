"""Build guarded textureLod compute cases and exact vulkan_fsrun references.

In the output directory, source env.sh, then for each case run
FSRUN_DUMP=actual "$FSRUN" "$ICD" channels.spv 32 32 1
cmp actual channels.bin

Only channels can reuse the initial R sample to supply both R and B. The
other cases change one of the lookup inputs or insert an observable store.
"""

import argparse
from pathlib import Path
import struct
import subprocess


SIZE = 32
CASES = ("channels", "coord", "condition", "handle", "write")


def shader(case):
    coord = "uv.yx" if case == "coord" else "uv"
    condition = "p.y >= 5u" if case == "condition" else "inside"
    texture = "other" if case == "handle" else "source"
    store = "result.value[id].w = float(id + 1u);"
    return f"""#version 450
#extension GL_EXT_control_flow_attributes : require
layout(local_size_x = 8, local_size_y = 8) in;
layout(binding = 0, std430) writeonly buffer Result {{ vec4 value[]; }} result;
layout(binding = 1) uniform texture2D source;
layout(binding = 2) uniform texture2D other;
layout(binding = 3) uniform sampler nearest;

void main()
{{
    uvec2 p = gl_GlobalInvocationID.xy;
    uint id = p.y * {SIZE}u + p.x;
    vec2 uv = (vec2(p) + 0.5) / {SIZE}.0;
    bool inside = p.x >= 5u;
    float first = 0.0;
    [[dont_flatten]] if (inside)
        first = textureLod(sampler2D(source, nearest), uv, 0.0).r;
    {store if case == "write" else ""}

    float red = -1.0, blue = -2.0;
    [[dont_flatten]] if (first < 0.75) {{
        [[dont_flatten]] if ((p.y & 3u) != 0u) {{
            red = 0.0;
            blue = 0.0;
            [[dont_flatten]] if ({condition}) {{
                vec4 second = textureLod(sampler2D({texture}, nearest), {coord}, 0.0);
                red = second.r;
                blue = second.b;
            }}
        }}
    }}
    result.value[id].xyz = vec3(first, red, blue);
    {"" if case == "write" else store}
}}
"""


def texel(x, y, other):
    # Exact half floats. Both axes, channels and images have distinct patterns.
    seed = 17 * x + 31 * y + 71 * other
    return tuple((1 + (seed + c * 53) % 251) / 256 for c in range(4))


def reference(case, x, y):
    inside = x >= 5
    first = texel(x, y, False)[0] if inside else 0.0
    red, blue = -1.0, -2.0
    if first < 0.75 and y % 4:
        red = blue = 0.0
        second_inside = y >= 5 if case == "condition" else inside
        if second_inside:
            u, v = (y, x) if case == "coord" else (x, y)
            red, _, blue, _ = texel(u, v, case == "handle")
    return struct.pack("<4f", first, red, blue, y * SIZE + x + 1)


def build(folder):
    folder.mkdir(parents=True, exist_ok=True)
    pixels = [(x, y) for y in range(SIZE) for x in range(SIZE)]
    (folder / "zero.bin").write_bytes(bytes(16 * len(pixels)))
    for image in ("source", "other"):
        (folder / f"{image}.rgba16f").write_bytes(b"".join(
            struct.pack("<4e", *texel(x, y, image == "other")) for x, y in pixels))
    (folder / "env.sh").write_text(
        f"export FSRUN_GROUPS={SIZE // 8}x{SIZE // 8} FSRUN_TEX_SIZE={SIZE}x{SIZE}\n"
        "export FSRUN_ROBUST=1 FSRUN_OUTPUT=s0b0 FSRUN_SSBO_s0b0=zero.bin\n"
        "export FSRUN_NEAREST_s0b3=1\n"
        "export FSRUN_TEX_FORMAT_s0b1=97 FSRUN_TEX_FILE_s0b1=source.rgba16f\n"
        "export FSRUN_TEX_FORMAT_s0b2=97 FSRUN_TEX_FILE_s0b2=other.rgba16f\n",
        encoding="ascii", newline="\n")
    for case in CASES:
        src = folder / f"{case}.comp"
        spv = folder / f"{case}.spv"
        src.write_text(shader(case), encoding="ascii")
        subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.1",
                        src, "-o", spv], check=True)
        subprocess.run(["spirv-val", "--target-env", "vulkan1.1", spv], check=True)
        (folder / f"{case}.bin").write_bytes(b"".join(reference(case, x, y) for x, y in pixels))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    build(parser.parse_args().directory)
