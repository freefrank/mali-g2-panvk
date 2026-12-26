"""Prepare a reproducible variant of post439b dispatch 196853 for vulkan_fsrun.

Use the directory from gfxr_fsrun.py with the captured reproject.spv added.
Keep the neighbourhood filter enabled, but read its neighbours from separate
images initialized with the pre-dispatch contents. The original shader can
observe writes from other invocations, so its output is not a reference here.
"""

import argparse
from hashlib import sha256
from pathlib import Path
import shutil
import struct
import subprocess


SOURCE = "ad6be9849179ab7c96135ca213d6b8896ae35f570f434957045c9fe85bad4b57"
VARIANT = "7401f4d31ec77a2b5afceceb5276c68d34c0b5a087f9c21acd66bcb8d2fc5151"


def isolate(data):
    # All result IDs, image types and bindings below belong to this module.
    if sha256(data).hexdigest() != SOURCE:
        raise ValueError("Expected the original reproject.spv from dispatch 196853")

    words = struct.unpack(f"<{len(data) // 4}I", data)
    out = list(words[:5])
    out[3] += 2  # New IDs %449 and %450.
    i = 5
    while i < len(words):
        count, op = words[i] >> 16, words[i] & 0xffff
        inst = list(words[i:i + count])
        # OpLoad image operands for OpImageRead %389 and %408. Leave the
        # per-pixel read %297 and all stores on the original bindings.
        if op == 61 and inst[2] in (388, 407):
            inst[3] = {21: 450, 19: 449}[inst[3]]
        out.extend(inst)
        if op == 71 and inst[1:] == [21, 33, 16]:
            for var, binding in ((449, 17), (450, 18)):
                out.extend([4 << 16 | 71, var, 34, 0])        # DescriptorSet 0
                out.extend([4 << 16 | 71, var, 33, binding])  # Binding
                out.extend([3 << 16 | 71, var, 24])           # NonWritable
        if op == 59 and inst[1:] == [89, 21, 0]:
            for image_type, var in ((88, 449), (89, 450)):
                out.extend([4 << 16 | 59, image_type, var, 0])  # OpVariable
        i += count

    variant = struct.pack(f"<{len(out)}I", *out)
    if sha256(variant).hexdigest() != VARIANT:
        raise ValueError("Unexpected reproject variant")
    return variant


def prepare(src, dest):
    variant = isolate((src / "reproject.spv").read_bytes())
    params = (src / "s0b9.bin").read_bytes()
    if len(params) != 68 or struct.unpack_from("<I", params, 64)[0] != 1:
        raise ValueError("Expected the captured allow_non_determinism flag to be set")

    env = (src / "env.sh").read_text(encoding="ascii").rstrip()
    dest.mkdir()
    (dest / "variant.spv").write_bytes(variant)
    subprocess.run(["spirv-val", "--target-env", "vulkan1.1", dest / "variant.spv"], check=True)
    for name in ["s1b0.bin", *(f"s0b{i}.bin" for i in range(9, 17))]:
        shutil.copyfile(src / name, dest / name)
    # Each binding creates a distinct image, even when sharing a file.
    with (dest / "env.sh").open("w", encoding="ascii", newline="\n") as f:
        print(env, file=f)
        print("export FSRUN_NEAREST_s0b2=1 FSRUN_ROBUST=1 FSRUN_ROBUST_IMAGE=1 "
              "MESA_SHADER_CACHE_DISABLE=true", file=f)
        for binding, fmt, width in ((17, 97, 1920), (18, 37, 640)):
            print(f"export FSRUN_TEX_FILE_s0b{binding}=s0b{binding - 2}.bin "
                  f"FSRUN_TEX_FORMAT_s0b{binding}={fmt} FSRUN_TEX_SIZE_s0b{binding}={width}x368",
                  file=f)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case", type=Path)
    parser.add_argument("new_directory", type=Path)
    args = parser.parse_args()
    prepare(args.case, args.new_directory)
