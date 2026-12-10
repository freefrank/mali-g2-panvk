"""Trace LOR shadow map generation and projection from complete render-state.txt files.

The known projection pairs (LOR gpu/temporal_jitter.h, IsShadowProjectionPair)
sample the shadow map at t1. Follow the last observed write to that address;
only a depth resolve from this frame establishes its producing target. Supply
--shadow-address for a controlled comparison where the projection is disabled.
Target draw counts cover depth/stencil draws on the same base, pitch and depth
format since the preceding resolve of that target (or frame start). These are
candidate writers; partial resolves, preserved contents, and coverage can make
the actual contributing set different. Earlier frames are never inferred.
Other draws need an explicit binding trace or a matching portable pack slot
mask. A leftover fetch register alone is reported as unverified. A declared
texture can still be skipped by the shader on individual fragments.
Indexed elements and draw counts come from guest commands, not GPU timings.
"""

import argparse
from collections import defaultdict
from dataclasses import dataclass, field
import hashlib
import json
from pathlib import Path
import re
import struct


PROJECTION_VS = "99c2b4b0960a9ccd"
PROJECTION_PS = set("""
d55a20d004031279 67b10ad6a0e3d811 a195c4db25859691 04649260f1b96778
3ddddf554d19e6d5 7985cac15bd23af0 230fb18cbd76739f 55d83a2f4612a41b
9a2473d303785a5a d2b7b151fbad68ab aa57d5d3f60cde53 fa9c9d4fe29fc6ce
""".split())
DRAW = re.compile(r"draw (\d+) prim=\d+ indices=(\d+) indexed=(true|false)\b")
REG = re.compile(r"([\da-f]{4}) ([\da-f]{8})$")
FIELDS = re.compile(r"(\w+)=([^ ]+)")


@dataclass
class Draw:
    number: int
    elements: int
    indexed: bool
    pair: tuple = ()
    target: tuple = ()
    textures: dict = field(default_factory=dict)
    bindings: dict = field(default_factory=dict)
    resolve: int = 0
    depth_copy: bool = False


def read_frame(path):
    draws, regs = [], {}
    draw = None
    frame = end = submitted = None
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("Frame "):
            frame = int(line.split()[1])
        elif line.startswith("draw "):
            match = DRAW.match(line)
            if not match:
                raise ValueError("invalid draw header")
            number, elements, indexed = match.groups()
            if int(number) != len(draws):
                raise ValueError("missing or repeated draw number")
            draw = Draw(int(number), int(elements), indexed == "true")
            draws.append(draw)
        elif match := REG.fullmatch(line):
            regs[int(match[1], 16)] = int(match[2], 16)
        elif line.startswith(("shaders ", "resolve ")):
            if draw is None or draw.pair or draw.resolve:
                raise ValueError("missing or duplicate command for draw")
            fields = dict(FIELDS.findall(line))
            draw.target = (regs[0x2002] & 0xfff, regs[0x2000] & 0x3fff,
                           (regs[0x2002] >> 16) & 1)
            if line.startswith("resolve "):
                draw.resolve = int(fields["address"], 16)
                if regs[0x2208] & 7 != 6 or draw.resolve != regs[0x2319] & 0x1fffffff:
                    raise ValueError(f"resolve disagrees with registers on draw {draw.number}")
                draw.depth_copy = regs[0x2318] & 7 == 4
            else:
                draw.pair = fields["vs"], fields["ps"]
                if (not all(re.fullmatch(r"[0-9a-f]{16}", h) for h in draw.pair)
                        or int(draw.pair[0], 16) == 0 or fields.get("ps_status") == "shader_unavailable"):
                    raise ValueError(f"missing shader identity on draw {draw.number}")
                # Depth target traffic includes depth/stencil enable and a bound
                # target; per-sample depth writes depend on the pipeline/tests.
                if not regs[0x2200] & 3:
                    draw.target = ()
                for slot in range(32):
                    fetch = 0x4800 + slot * 6
                    if regs[fetch] & 3 == 2:
                        draw.textures[slot] = (regs[fetch + 1] & 0xfffff000) or (regs[fetch + 5] & 0xfffff000)
        elif line.startswith("texture_binding "):
            if draw is None:
                raise ValueError("texture binding outside a draw")
            fields = dict(FIELDS.findall(line))
            draw.bindings[int(fields["slot"])] = int(fields["guest_fetch_address"], 0)
        elif line.startswith("end frame="):
            fields = dict(FIELDS.findall(line))
            end, submitted = int(fields["frame"]), int(fields["submitted_draws"])
    if frame is None or frame != end or not draws:
        raise ValueError("missing matching frame header/footer or draw stream")
    if any(not (d.pair or d.resolve) for d in draws) or submitted != sum(bool(d.pair) for d in draws):
        raise ValueError("incomplete shader/resolve records or submitted draw count mismatch")
    return frame, draws


def slot_masks(path):
    # Read only the portable pack index (gpu/shader/portable_shader_pack.cpp).
    with path.open("rb") as f:
        h = f.read(128)
        if len(h) != 128 or h[:8] != b"LOSPVPK1" or struct.unpack_from("<II", h, 8) != (1, 128):
            raise ValueError("invalid portable SPIR-V header")
        offset, size, length, count, blobs, blocks = struct.unpack_from("<QQQIII", h, 48)
        if size > 16 << 20 or offset + size + 40 != length or length != path.stat().st_size:
            raise ValueError("invalid portable pack index bounds")
        f.seek(offset)
        index = f.read(size)
        if f.read(8) != b"LOSPVEND":
            raise ValueError("missing portable pack footer")
    if any(h[88:120]) and hashlib.sha256(index).digest() != h[88:120]:
        raise ValueError("portable pack index checksum mismatch")
    start = 28 + struct.unpack_from("<I", index, 24)[0]
    if start + count * 76 + blobs * 12 + blocks * 48 != size:
        raise ValueError("unsupported portable pack index layout")
    masks = {}
    for pos in range(start, start + count * 76, 76):
        guest_hash, flags = struct.unpack_from("<QI", index, pos)
        masks[(flags & 1, f"{guest_hash:016x}")] = struct.unpack_from("<I", index, pos + 32)[0]
    return masks


def summary(draws):
    groups = defaultdict(list)
    for d in draws:
        groups[d.pair].append(d)
    return {"draws": len(draws), "indexed_elements": sum(d.elements for d in draws if d.indexed),
            "nonindexed_vertices": sum(d.elements for d in draws if not d.indexed),
            "pairs": [{"vs": vs, "ps": ps, "draws": len(group), "first": group[0].number,
                       "indexed_elements": sum(d.elements for d in group if d.indexed),
                       "nonindexed_vertices": sum(d.elements for d in group if not d.indexed)}
                      for (vs, ps), group in sorted(groups.items())]}


def analyze(draws, masks, reference):
    last_write, links, projection, unlinked = {}, defaultdict(set), [], []
    for d in draws:
        if d.resolve:
            last_write[d.resolve] = d
            if d.depth_copy and d.resolve == reference:
                links[d.number].add("reference_address")
        elif d.pair[0] == PROJECTION_VS and d.pair[1] in PROJECTION_PS:
            projection.append(d)
            write = last_write.get(d.textures.get(1))
            if write and write.depth_copy:
                links[write.number].add("projection_slot_1")
            else:
                unlinked.append(d.number)

    # A reference address lets the off run report zero linked work. Without
    # a reference or a same-frame link, the target identity is unknown.
    known = bool(links or reference)
    last_depth, last_write, producer = {}, {}, []
    other, possible = [], []
    for d in draws:
        if d.resolve:
            last_write[d.resolve] = d.number
            if d.depth_copy:
                since = last_depth.get(d.target, -1) + 1
                if d.number in links:
                    producer.extend(p for p in draws[since:d.number] if p.pair and p.target == d.target)
                last_depth[d.target] = d.number
        elif d.pair[0] != PROJECTION_VS or d.pair[1] not in PROJECTION_PS:
            slots = [s for s, a in d.textures.items() if last_write.get(a) in links]
            declared = [masks.get((stage, h), 0 if int(h, 16) == 0 else None)
                        for stage, h in enumerate(d.pair)]
            if any(last_write.get(a) in links for a in d.bindings.values()) or any(
                    m is not None and m & (1 << s) for m in declared for s in slots):
                other.append(d)
            elif slots and None in declared:
                possible.append(d)
    return {"guest_draw_commands": len(draws), "known_projection": summary(projection),
            "projection_without_same_frame_depth_resolve": unlinked,
            "shadow_resolves": [{"draw": n, "address": hex(draws[n].resolve),
                                 "depth_base": hex(draws[n].target[0]), "pitch": draws[n].target[1],
                                 "depth_format": draws[n].target[2], "evidence": sorted(links[n])}
                                for n in sorted(links)] if known else None,
            "draws_on_resolved_depth_target": summary(producer) if known else None,
            "other_draws_with_declared_or_traced_binding": summary(other) if known else None,
            "other_draws_with_unverified_slot": summary(possible) if known else None}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="+", type=Path, help="render-state.txt files or capture directories")
    parser.add_argument("--shadow-address", type=lambda s: int(s, 0), help="known resolved guest address")
    parser.add_argument("--pack", type=Path, help="matching portable_vk.lospv for guest shader texture slot masks")
    args = parser.parse_args()
    try:
        masks = slot_masks(args.pack) if args.pack else {}
        paths = []
        for arg in args.paths:
            matches = sorted(arg.rglob("render-state.txt")) if arg.is_dir() else [arg]
            if not matches:
                raise ValueError(f"{arg}: no render-state.txt")
            paths.extend(matches)
        for path in dict.fromkeys(paths):
            frame, draws = read_frame(path)
            print(json.dumps({"path": str(path), "frame": frame, **analyze(draws, masks, args.shadow_address)}))
    except (OSError, ValueError, KeyError, struct.error, IndexError) as e:
        parser.exit(1, f"incomplete or unsupported input ({locals().get('path', '')}): {e}\n")


if __name__ == "__main__":
    main()
