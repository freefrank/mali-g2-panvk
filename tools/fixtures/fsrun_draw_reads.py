"""Build matching vertex and fragment shaders for FSRUN_RECORD with FSRUN_VS_SHARED."""

import argparse
from pathlib import Path
import subprocess


def build(out, count):
    blocks = "".join(
        f"layout(set = 0, binding = {i}, std430) readonly buffer B{i} {{ vec4 v; }} b{i};\n"
        for i in range(count)
    )
    reads = "".join(f" + b{i}.v" for i in range(count))
    shaders = {
        "vert": f"""void main()
{{
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(2.0 * p - 1.0, 0.0, 1.0){reads};
}}
""",
        "frag": f"""layout(location = 0) out vec4 c;
void main()
{{
    c = vec4(0.5){reads};
}}
""",
    }
    for stage, body in shaders.items():
        source = out / f"r{count}.{stage}"
        source.write_text("#version 450\n" + blocks + body, encoding="utf-8")
        spv = out / f"{source.name}.spv"
        subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.1",
                        source, "-o", spv], check=True)
        subprocess.run(["spirv-val", "--target-env", "vulkan1.1", spv], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for count in (0, 4, 24):
        build(args.output, count)
