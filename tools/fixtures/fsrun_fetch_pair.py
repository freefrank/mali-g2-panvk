"""Generate five branchless texelFetch compute shaders in the current directory.

    python3 "$REPO/tools/fixtures/fsrun_fetch_pair.py"
    FSRUN_OUTPUT=s0b3 FSRUN_TEX_FORMAT_b3=97 "$FSRUN" "$DRIVER" linear7.spv 256 256 1

Use power-of-two dimensions of at least 8 for full 8x8 groups and wraparound.
linear7/scatter7 use two textures at seven taps. linear4/scatter4 add a third
texture with a dependent coordinate. In the dependent control the second fetch
itself needs the first result. The only write is one RGBA16F pixel per thread.
"""

from pathlib import Path
import subprocess


HEADER = """
layout(local_size_x=8, local_size_y=8) in;
layout(binding=0) uniform sampler2D normals;
layout(binding=1) uniform sampler2D albedo;
#ifdef THIRD
layout(binding=2) uniform sampler2D lighting;
#endif
layout(binding=3, rgba16f) writeonly uniform image2D dst;
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    ivec2 q = p;
#ifdef SCATTER
    q.x = (q.x + 37*q.y) & (imageSize(dst).x - 1);
    q.y = (q.y + 53*q.x) & (imageSize(dst).y - 1);
#endif
"""

DEPENDENT = """
    vec4 v = texelFetch(normals, q, 0);
    vec3 n = v.xyz*2.0 - 1.0;
    float diffuse = clamp(dot(n, vec3(0.25, 0.5, 0.75)), 0.0, 1.0);
    float light = 0.125 + (1.0 - 0.5*v.a)*diffuse;
    q.x = (q.x + int(v.a*16.0)) & (imageSize(dst).x - 1);
    vec4 color = texelFetch(albedo, q, 0);
    vec3 out_rgb = color.rgb*light;
    imageStore(dst, p, vec4(out_rgb, color.a));
}
"""


def taps(count):
    body = """
    ivec2 mask = imageSize(dst) - 1;
    vec4 accum = vec4(0);
    ivec2 center = q;
"""
    for i in range(count):
        coord = f"(center + ivec2({5*i}, {3*i})) & mask" if i else "center"
        weight = "" if count == 4 else " * (a.a*0.5 + 0.5)"
        body += f"""
    {{
        q = {coord};
        vec4 a = texelFetch(normals, q, 0);
        float k = clamp(dot(a.xyz*2.0 - 1.0, vec3(0.25, 0.5, 0.75)), 0.0, 1.0){weight};
        vec4 b = texelFetch(albedo, q, 0);
#ifdef THIRD
        vec4 c = texelFetch(lighting, (q + ivec2(int(k*8.0), 1)) & mask, 0);
        accum += b*k*c;
#else
        accum += b*k + a;
#endif
    }}
"""
    return body + f"    imageStore(dst, p, accum / {count}.0);\n}}\n"


def generate(name, body, *defines):
    source = Path(name + ".comp")
    preamble = "#version 450\n" + "".join(f"#define {d}\n" for d in defines)
    source.write_text(preamble + HEADER + body, encoding="ascii")
    output = source.with_suffix(".spv")
    target = ["--target-env", "vulkan1.1"]
    subprocess.run(["glslangValidator", "-V", *target, source, "-o", output], check=True)
    subprocess.run(["spirv-val", *target, output], check=True)


if __name__ == "__main__":
    for count in (4, 7):
        defines = ["THIRD"] if count == 4 else []
        generate(f"linear{count}", taps(count), *defines)
        generate(f"scatter{count}", taps(count), *defines, "SCATTER")
    generate("dependent", DEPENDENT)
