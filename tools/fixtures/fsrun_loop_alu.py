"""Generate compute loops with invariant coefficients and variable trip counts."""

import argparse
from pathlib import Path
import struct
import subprocess


def component(i):
    return f"seed[{i // 4}].{'xyzw'[i % 4]}"


def shader(op, count, steps):
    lines = ["""#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) buffer Result { float dst[]; };
layout(set = 0, binding = 1, std140) uniform Params { vec4 seed[8]; int steps; };
void main() {
    uint j = gl_GlobalInvocationID.x;
    float t = 0.2 + float(j % 97u) * 0.005;"""]
    bound = "steps" if steps is None else str(steps)
    lines.append(f"    for (int i = 0; i < {bound}; i++) {{")
    for i in range(count):
        x, y = component(i), component(i + 1)
        coefficient = (
            f"inversesqrt(0.51 + {x} * {x})",
            f"1.0 / (1.0 + abs({x}))",
            f"exp2(-{x} * {x})",
            f"clamp(1.0 - 2.0 * {x}, 0.5, 2.0)",
            f"1.0 / sqrt(1.0 + {x} * {x} + {y} * {y})",
            f"pow(0.5 + abs({x}), 1.23)",
        )[op]
        lines.append(f"        t = fract(t * ({coefficient}) + {y} * t * t + 0.12345);")
    lines.extend(["    }", "    dst[j] = t;", "}", ""])
    return "\n".join(lines)


def generate(out, fixed_steps):
    out.mkdir(parents=True, exist_ok=True)
    for count in (8, 12, 16, 20, 24):
        for op in range(6):
            source = out / f"iter{op}-{count}.comp"
            source.write_text(shader(op, count, fixed_steps), encoding="ascii")
            spv = out / f"{source.name}.spv"
            subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.1",
                            source, "-o", spv], check=True)
            subprocess.run(["spirv-val", "--target-env", "vulkan1.1", spv], check=True)

    seeds = [(i + 1) / 64 for i in range(32)]
    for steps in (0, 1, 8):
        (out / f"params{steps}.bin").write_bytes(struct.pack("<32fi12x", *seeds, steps))
    (out / "zero.bin").write_bytes(bytes(1024 * 64 * 4))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--steps", type=int, choices=(0, 1, 2, 3, 4, 8),
                        help="compile a constant loop bound instead of reading the UBO")
    args = parser.parse_args()
    generate(args.output, args.steps)
