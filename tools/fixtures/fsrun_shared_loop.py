"""Build paired shared-memory reads and loop-invariant arithmetic for vulkan_fsrun.

From the output directory, source env.sh and run
FSRUN_DUMP=actual "$FSRUN" "$ICD" odd.spv 1 1 1
cmp actual odd.bin

The odd loop reads each word twice except the last. Even and dynamic change
the exit condition. Write changes the high half before the next iteration.
Barrier retains the same values but requires every synchronization point.
The live case also uses each divisor before the loop and extends the
dependency chain to keep the quotients live through a longer loop body.
"""

import argparse
from pathlib import Path
import struct
import subprocess


GROUPS = 32
SEED = 0x1234abcd
DIVISORS = (2, 4, 8, 2, 8, 4, 2, 8)
CASES = {"odd": 17, "even": 16, "dynamic": 15, "write": 17, "barrier": 17, "live": 17}
MIX_ROUNDS = 10


def shader(case):
    limit = "min(u.count, 18u)" if case == "dynamic" else f"{CASES[case]}u"
    extra = {"write": "words[lane][i >> 1u] = packed ^ (a << 16u);",
             "barrier": "barrier();"}.get(case, "")
    stores = "\n".join(
        f"    words[lane][{j}] = seed + {j}u * 0x9e3779b9u;" for j in range(9)
    )
    if case == "live":
        stores = "".join(
            f"    seed += floatBitsToUint(u.divisor[{j // 4}][{j % 4}]) * {2 * j + 1}u;\n"
            for j in range(8)
        ) + stores
        mix = []
        for j in range(MIX_ROUNDS):
            lhs, rhs = "abcd"[j % 4], "dabc"[j % 4]
            mix.append(f"{lhs} = ({lhs} ^ {rhs}) * {2 * j + 3}u + v;")
        extra = "\n        ".join(mix)
    quotients = "\n".join(
        f"        q{j} = (x + {8 * j + 1}.0) / u.divisor[{j // 4}][{j % 4}];"
        for j in range(8)
    )
    return f"""#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) writeonly buffer Result {{ uvec4 value[]; }} result;
layout(set = 0, binding = 1, std140) uniform Inputs {{
    vec4 divisor[2];
    uint count;
    uint seed;
}} u;
shared uint words[64][9];

void main()
{{
    uint id = gl_GlobalInvocationID.x;
    uint lane = gl_LocalInvocationID.x;
    uint seed = id * 0x85ebca6bu + u.seed;
{stores}
    float x = float(8u * (id + 1u));
    float q0, q1, q2, q3, q4, q5, q6, q7;
    uint a = seed, b = id, c = ~seed, d = 1u;
    uint i = 0u;
    do {{
        uint packed = words[lane][i >> 1u];
        uint v = (i & 1u) == 0u ? packed & 65535u : packed >> 16u;
{quotients}
        a = (a ^ (v + uint(q0))) * 33u + uint(q4);
        b = (b + (v ^ uint(q1))) * 17u + uint(q5);
        c = (c ^ (a + uint(q2))) * 13u + uint(q6);
        d = (d + (b ^ uint(q3))) * 31u + uint(q7);
        {extra}
        ++i;
    }} while (i < {limit});
    result.value[id] = uvec4(a, b, c, d) ^ uvec4(q0 + q1, q2 + q3, q4 + q5, q6 + q7);
}}
"""


def reference(case, index):
    mask = 0xffffffff
    seed = (index * 0x85ebca6b + SEED) & mask
    if case == "live":
        bits = struct.unpack("<8I", struct.pack("<8f", *DIVISORS))
        seed = (seed + sum(value * (2 * j + 1) for j, value in enumerate(bits))) & mask
    words = [(seed + j * 0x9e3779b9) & mask for j in range(9)]
    # Exact binary fractions in eighths. Neither the quotients nor the sums
    # converted to uint land on an integer boundary.
    q8 = [(8 * (index + j + 1) + 1) * (8 // den) for j, den in enumerate(DIVISORS)]
    q = [x // 8 for x in q8]
    a, b, c, d = seed, index, seed ^ mask, 1
    for i in range(CASES[case]):
        v = (words[i // 2] >> (16 * (i % 2))) & 65535
        a = ((a ^ (v + q[0])) * 33 + q[4]) & mask
        b = ((b + (v ^ q[1])) * 17 + q[5]) & mask
        c = ((c ^ (a + q[2])) * 13 + q[6]) & mask
        d = ((d + (b ^ q[3])) * 31 + q[7]) & mask
        if case == "write":
            words[i // 2] ^= (a << 16) & mask
        elif case == "live":
            acc = [a, b, c, d]
            for j in range(MIX_ROUNDS):
                k = j % 4
                acc[k] = ((acc[k] ^ acc[k - 1]) * (2 * j + 3) + v) & mask
            a, b, c, d = acc
    return struct.pack("<4I", *(acc ^ ((q8[j] + q8[j + 1]) // 8)
                                for j, acc in zip(range(0, 8, 2), (a, b, c, d))))


def build(folder):
    folder.mkdir(parents=True, exist_ok=True)
    (folder / "zero.bin").write_bytes(bytes(64 * GROUPS * 16))
    (folder / "inputs.bin").write_bytes(struct.pack("<8fII8x", *DIVISORS, CASES["dynamic"], SEED))
    (folder / "env.sh").write_text(
        f"export FSRUN_GROUPS={GROUPS}x1 FSRUN_ROBUST=1 FSRUN_OUTPUT=s0b0\n"
        "export FSRUN_SSBO_s0b0=zero.bin FSRUN_UBO_s0b1=inputs.bin\n",
        encoding="ascii", newline="\n")
    for case in CASES:
        src = folder / f"{case}.comp"
        spv = folder / f"{case}.spv"
        src.write_text(shader(case), encoding="ascii")
        subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.1",
                        src, "-o", spv], check=True)
        subprocess.run(["spirv-val", "--target-env", "vulkan1.1", spv], check=True)
        (folder / f"{case}.bin").write_bytes(
            b"".join(reference(case, i) for i in range(64 * GROUPS)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    build(parser.parse_args().directory)
