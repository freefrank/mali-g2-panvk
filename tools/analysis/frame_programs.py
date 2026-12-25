"""Match frame_capture draws to PanVK v15 pipeline cache files, one pipeline per file.

Run under WSL with libxxhash.so.0. The candidates are hints, not proof of identity.
"""
import argparse
import collections
import ctypes
import json
from pathlib import Path
import struct


def index_programs(paths, wanted):
    xxh32 = ctypes.CDLL("libxxhash.so.0").XXH32
    xxh32.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32]
    xxh32.restype = ctypes.c_uint32
    index = collections.defaultdict(set)
    for path in paths:
        data = path.read_bytes()
        # PanVK serializes a uint32 length followed by the padded program.
        for offset in range(0, len(data) - 4, 4):
            size, = struct.unpack_from("<I", data, offset)
            start = offset + 4
            if not size or size % 128 or size > len(data) - start:
                continue
            tag = f"{xxh32(data[start:start + size], size, 0):08x}"
            if tag in wanted:
                index[tag, size].add(path.stem)
    return index


def match(frames, paths):
    counts = collections.Counter(
        (draw["vs"], draw["fs"], draw["bytes"])
        for frame in frames for draws in frame.get("fragment_draws", {}).values()
        for draw in draws
    )
    if not counts:
        raise ValueError("No tagged draws in these frames")
    wanted = {tag for vs, fs, _ in counts for tag in (vs, fs) if tag}
    index = index_programs(paths, wanted)
    # frames.json retains the fragment size, but only the vertex hash.
    by_hash = collections.defaultdict(set)
    for (tag, _), names in index.items():
        by_hash[tag].update(names)
    rows = []
    totals = collections.Counter()
    for (vs, fs, size), count in counts.items():
        names = by_hash[vs]
        if fs is not None:
            names = names.intersection(index[fs, size])
        totals[len(names)] += count
        rows.append(dict(vs=vs, fs=fs, bytes=size, draws=count, candidates=sorted(names)))
    return dict(frames=len(frames), draws=sum(counts.values()),
                draws_by_candidate_count=dict(sorted(totals.items())), programs=rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frames", type=Path, help="frame_capture raw/frames.json")
    parser.add_argument("cache", type=Path, help="directory of named paired pipeline .bin files")
    args = parser.parse_args()
    paths = sorted(args.cache.glob("*.bin"))
    if not paths:
        parser.error("No .bin files in cache directory")
    print(json.dumps(match(json.loads(args.frames.read_text()), paths), indent=2))
