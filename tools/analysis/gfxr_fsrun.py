"""Stage one GFXReconstruct raw dispatch dump for vulkan_fsrun.

For 2D dispatches with UBOs, storage buffers, mip-zero textures
and storage images. Indirect counts are replayed as a direct dispatch.
Supply the original SPIR-V separately. Check the shader for sampler state,
push constants, device addresses, view swizzles and specialization before
use. Validate a single invocation against reference.bin on the replay ICD.
"""
import argparse
import json
from pathlib import Path
import shutil

# VkFormat, bytes per texel. Keep in sync with vulkan_fsrun.c.
FORMATS = {
    "R8_UNORM": (9, 1), "R8G8B8A8_UNORM": (37, 4), "R8G8B8A8_SNORM": (38, 4),
    "R8G8B8A8_SRGB": (43, 4), "B8G8R8A8_UNORM": (44, 4),
    "A2B10G10R10_UNORM_PACK32": (64, 4), "R16_SFLOAT": (76, 2),
    "R16G16_SFLOAT": (83, 4), "R16G16B16A16_SNORM": (92, 8),
    "R16G16B16A16_SFLOAT": (97, 8), "B10G11R11_UFLOAT_PACK32": (122, 4),
    "R32_UINT": (98, 4), "R32_SINT": (99, 4), "R32_SFLOAT": (100, 4),
    "R32G32_UINT": (101, 8), "R32G32_SFLOAT": (103, 8),
    "R32G32B32A32_SFLOAT": (109, 16),
}


def positive(n):
    if type(n) is not int or n <= 0:
        raise ValueError(f"Expected a positive integer, got {n!r}")
    return n


def prepare(manifest, index, dest, *, buffer_output=None, depth=(), first_layer=()):
    if buffer_output == "":
        raise ValueError("Empty storage buffer selection")
    entries = json.loads(manifest.read_text(encoding="utf-8"))
    opts = entries[0]["header"]["DumpResourcesOptions"]
    if not all(opts[k] for k in ("DumpBeforeCommand", "DumpAllDescriptors", "DumpRawImages")):
        raise ValueError("Need raw images and all descriptors before dispatch")
    if opts["BinaryFileCompressionType"].lower() != "none":
        raise ValueError("Need uncompressed .bin files")
    commands = [cmd for entry in entries for cmd in entry.get("dispatchCommands", [])]
    matches = [cmd for cmd in commands if cmd["dispatchIndex"] == index]
    if len(matches) != 1:
        raise ValueError(f"Expected one dispatch at {index}, found {len(matches)}")
    cmd = matches[0]
    # Some dump versions reuse a previous descriptor slice for another dispatch.
    other_files = {d["file"] for other in commands if other is not cmd
                   for d in other["descriptors"]["compute"] if "file" in d}
    p = cmd["parameters"]
    if p["dispatchType"] not in ("vkCmdDispatch", "vkCmdDispatchIndirect") or p["groupCountZ"] != 1:
        raise ValueError("Need a 2D dispatch with resolved group counts")
    env = {"FSRUN_GROUPS": f'{positive(p["groupCountX"])}x{positive(p["groupCountY"])}'}
    sources = {}
    seen = set()
    images = set()
    buffers = set()
    depth = set(depth)
    first_layer = set(first_layer)

    def resource(filename, size):
        # Use adjacent files only, even when the dump records absolute paths.
        src = manifest.parent / Path(filename.replace("\\", "/")).name
        if src.suffix != ".bin" or src.is_symlink() or src.stat().st_size != positive(size):
            raise ValueError(f"Invalid raw resource {src}, expected {size} bytes")
        return src

    def stage(name, filename, size):
        sources[name] = resource(filename, size)
        return name

    for d in cmd["descriptors"]["compute"]:
        s, b = d["set"], d["binding"]
        if type(s) is not int or type(b) is not int or not 0 <= s < 8 or b < 0:
            raise ValueError("Invalid descriptor location")
        key = f"s{s}b{b}"
        if key in seen or d["arrayIndex"] != 0:
            raise ValueError(f"{key}: arrays and duplicate bindings are unsupported")
        seen.add(key)
        kind = d["type"]
        if d.get("file") in other_files:
            raise ValueError(f"{key}: shared buffer dump, export this dispatch separately")
        if kind == "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER":
            if buffer_output and d["bufferId"] in buffers:
                raise ValueError(f"{key}: aliased storage buffers are unsupported")
            buffers.add(d.get("bufferId"))
            name = stage(f"{key}.bin", d["beforeFile"], d["size"])
            after = resource(d["file"], d["size"])
            with sources[name].open("rb") as a, after.open("rb") as bfile:
                while block := a.read(65536):
                    if block != bfile.read(len(block)):
                        if not buffer_output:
                            raise ValueError(f"{key}: modified storage buffer")
                        env[f"FSRUN_RESET_{key}"] = 1
                        break
            if buffer_output:
                if key == buffer_output:
                    env["FSRUN_OUTPUT"] = key
                    env["TARGET_W"] = env["TARGET_H"] = 1
                    stage("reference.bin", d["file"], d["size"])
                else:
                    stage(f"reference-{key}.bin", d["file"], d["size"])
            env[f"FSRUN_SSBO_{key}"] = name
            continue
        if kind in ("VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER", "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC"):
            # GFXReconstruct has already applied the descriptor and dynamic offsets.
            env[f"FSRUN_UBO_{key}"] = stage(f"{key}.bin", d["file"], d["size"])
            continue
        target = kind == "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE"
        if not target and kind != "VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE":
            raise ValueError(f"{key}: unsupported descriptor {kind}")
        if d["imageId"] in images:
            raise ValueError(f"{key}: aliased images are unsupported")
        images.add(d["imageId"])
        w, h, z = d["extent"]
        if d["imageType"] != "VK_IMAGE_TYPE_2D" or z != 1 or d["sampleCount"] != 1:
            raise ValueError(f"{key}: expected a single-sampled 2D image")
        if key in first_layer:
            if target or positive(d["layers"]) == 1:
                raise ValueError(f"{key}: expected a sampled image array")
            first_layer.remove(key)
            env[f"FSRUN_FIRST_LAYER_{key}"] = 1
        elif d["layers"] != 1:
            raise ValueError(f"{key}: array layers require explicit --first-layer")
        resources = d["subresources"]
        if key in depth:
            if target or d["format"] not in ("VK_FORMAT_D32_SFLOAT", "VK_FORMAT_D32_SFLOAT_S8_UINT"):
                raise ValueError(f"{key}: expected a sampled D32 image")
            depth.remove(key)
            resources = [r for r in resources if r["aspect"] == "DEPTH"]
            fmt, stride = 126, 4
        else:
            if any(r["aspect"] != "COLOR" for r in resources):
                raise ValueError(f"{key}: expected color or explicit --depth")
            fmt, stride = FORMATS[d["format"].removeprefix("VK_FORMAT_")]
        if len(resources) != 1:
            raise ValueError(f"{key}: expected one subresource for the selected aspect")
        r = resources[0]
        if r["mipLevel"] or r["arrayLayer"] or r["depth"] or r["dimensions"] != d["extent"]:
            raise ValueError(f"{key}: expected mip zero and layer zero")
        size = positive(w) * positive(h) * stride
        if r["size"] != size:
            raise ValueError(f"{key}: expected tightly packed pixels")
        env[f"FSRUN_TEX_FORMAT_{key}"] = fmt
        env[f"FSRUN_TEX_SIZE_{key}"] = f"{w}x{h}"
        if target:
            if buffer_output:
                raise ValueError("Mixed storage image and buffer outputs are unsupported")
            if r["beforeSize"] != size:
                raise ValueError(f"{key}: storage image size changed")
            if "FSRUN_OUTPUT" not in env:
                env["TARGET_W"], env["TARGET_H"] = w, h
                env["FSRUN_OUTPUT"] = key
                reference = "reference.bin"
            else:
                reference = f"reference-{key}.bin"
            stage(reference, r["file"], size)
            env[f"FSRUN_TEX_FILE_{key}"] = stage(f"{key}.bin", r["beforeFile"], size)
        else:
            env[f"FSRUN_TEX_FILE_{key}"] = stage(f"{key}.bin", r["file"], size)
    if depth or first_layer:
        raise ValueError(f"Missing sampled images: {sorted(depth | first_layer)}")
    if "reference.bin" not in sources:
        if buffer_output is not None:
            raise ValueError(f"Missing storage buffer {buffer_output}")
        raise ValueError("Missing storage image")
    dest.mkdir()
    for name, src in sources.items():
        shutil.copyfile(src, dest / name)
    with (dest / "env.sh").open("w", encoding="ascii", newline="\n") as f:
        for name, value in env.items():
            print(f"export {name}={value}", file=f)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("dispatch_index", type=int)
    parser.add_argument("new_directory", type=Path)
    parser.add_argument("--buffer-output", help="choose a storage buffer (e.g. s0b9) instead of an image")
    parser.add_argument("--depth", action="append", default=[], metavar="KEY",
                        help="use only the D32 depth aspect of a sampled image (repeatable)")
    parser.add_argument("--first-layer", action="append", default=[], metavar="KEY",
                        help="repeat layer zero of a sampled array when the shader only reads it (repeatable)")
    args = parser.parse_args()
    try:
        prepare(args.manifest, args.dispatch_index, args.new_directory, buffer_output=args.buffer_output,
                depth=args.depth, first_layer=args.first_layer)
    except (OSError, KeyError, ValueError, TypeError, IndexError) as err:
        parser.error(f"cannot stage dump: {err}")
