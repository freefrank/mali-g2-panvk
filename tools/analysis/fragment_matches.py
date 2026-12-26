"""Find exact fragment counter matches across Mali G2 perf.bin captures.

Indices are zero-based records in each whole file. One completed fragment job
does not isolate a job's work within a sampling interval. Matching GPU-wide
counters establish neither display dimensions nor process ownership.
"""
import argparse
from collections import defaultdict
import hashlib
import json
from operator import itemgetter
from pathlib import Path

from live_frames import RECORD


# Raw record indices include both timestamps. Keep the Mali G2.xml names so
# the reported values can be interpreted without access to the original files.
COUNTERS = (
    (51, "GPU Front-end", "ITER_FRAG_JOB_COMPLETED"),
    (52, "GPU Front-end", "ITER_FRAG_TASK_COMPLETED"),
    (392, "Shader Core", "FRAG_PRIM_RAST"),
    (395, "Shader Core", "FRAG_WARPS"),
    (396, "Shader Core", "FRAG_PARTIAL_QUADS_RAST"),
    (397, "Shader Core", "FRAG_QUADS_RAST"),
    (398, "Shader Core", "FRAG_QUADS_EZS_TEST"),
    (399, "Shader Core", "FRAG_QUADS_EZS_UPDATE"),
    (400, "Shader Core", "FRAG_QUADS_EZS_KILL"),
    (401, "Shader Core", "FRAG_LZS_TEST"),
    (402, "Shader Core", "FRAG_LZS_KILL"),
    (404, "Shader Core", "FRAG_PTILES"),
    (436, "Shader Core", "VARY_SLOT_32"),
    (437, "Shader Core", "VARY_SLOT_16"),
    (455, "Shader Core", "FRAG_SHADER_THREADS"),
    (483, "Shader Core", "FRAG_PRIMITIVES_OUT"),
    (493, "Shader Core", "BLEND_ISSUE"),
)
signature = itemgetter(*(index for index, _, _ in COUNTERS))
DEFAULT_MIN_QUADS = 100000


def analyze(paths, min_quads=DEFAULT_MIN_QUADS):
    if len(paths) < 2:
        raise ValueError("Need at least two captures")
    if min_quads < 0:
        raise ValueError("--min-quads must be nonnegative")
    seen = {}
    files = []
    groups = defaultdict(dict)
    for file_id, path in enumerate(paths):
        data = path.read_bytes()
        if not data or len(data) % RECORD.size:
            raise ValueError(f"Empty or truncated capture: {path}")
        # A renamed copy also cannot provide independent evidence.
        digest = hashlib.sha256(data).digest()
        if digest in seen:
            raise ValueError(f"Duplicate capture: {path} and {seen[digest]}")
        seen[digest] = path
        eligible = previous_end = 0
        for index, row in enumerate(RECORD.iter_unpack(data)):
            start, end = row[:2]
            if start >= end or start < previous_end:
                raise ValueError(f"Invalid timestamps in {path} at record {index}")
            previous_end = end
            if row[51] == 1 and not row[398] and not row[401] and row[397] >= min_quads:
                groups[signature(row)].setdefault(file_id, []).append(index)
                eligible += 1
        files.append(dict(path=str(path), samples=len(data) // RECORD.size, eligible=eligible))

    matches = [
        dict(values=values, files=[
            dict(file=file_id, count=len(indices), indices=indices)
            for file_id, indices in hits.items()
        ])
        for values, hits in sorted(groups.items()) if len(hits) > 1
    ]
    return dict(min_quads=min_quads, counters=COUNTERS, files=files, matches=matches)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("captures", type=Path, nargs="+", metavar="perf.bin")
    parser.add_argument("--min-quads", type=int, default=DEFAULT_MIN_QUADS,
                        help="minimum rasterized quads per sample (default %(default)s)")
    args = parser.parse_args()
    try:
        result = analyze(args.captures, args.min_quads)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, separators=(",", ":")))


if __name__ == "__main__":
    main()
