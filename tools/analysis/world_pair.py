"""Compare alternating shader variants within a single world519 recording."""
import argparse
from collections import Counter
import json
from pathlib import Path
from statistics import median

from fsrun_summary import RECORD
from world_compare import COST, LOAD, distance
from world_summary import counters, display_stamps, display_stats, window_clocks

PERIOD = 2_500_000_000
ORDER = (0, 1, 1, 0, 1, 0, 0, 1)
METRICS = {**LOAD, **COST, "core": 410, "tex_flits": 419, "tex_beats": 442,
           "external_writes": 303, "late_test": 399, "late_kill": 400}


def bindings(lines):
    counts = Counter()
    boundaries = {}
    for line in lines:
        if not line.startswith("bind "):
            continue
        _, tick, mode, count, mono, raw = line.split()
        tick, mode, count, mono, raw = map(int, (tick, mode, count, mono, raw))
        following = mono // PERIOD
        if mode != ORDER[tick % len(ORDER)] or following <= tick or count < 0:
            raise ValueError("Inconsistent bind log")
        if following == tick + 1:
            counts[tick] += count
        # Each recording thread logs its first changed shader bind of the next tick.
        boundaries[following] = min(boundaries.get(following, (mono, raw)), (mono, raw))
    return counts, boundaries


def windows(first, last, trace, counts, boundaries):
    rows = []
    for tick in sorted(counts):
        if not counts[tick] or tick not in boundaries or tick + 1 not in boundaries:
            continue
        start = tick * PERIOD
        mono, raw = boundaries[tick]
        end_mono, end_raw = boundaries[tick + 1]
        a, b = start + 400_000_000, start + PERIOD - 100_000_000
        if mono >= a or abs((raw - mono) - (end_raw - end_mono)) > 2_000_000:
            continue
        if a < trace[0] or b > trace[-1]:
            continue
        # Keep counter sums and frame counts on the same full present intervals.
        times = [t for t in trace if a <= t < b]
        if len(times) < 2:
            continue
        lo = times[0] + raw - mono
        hi = times[-1] + end_raw - end_mono
        if lo < first or hi > last:
            continue
        rows.append(dict(tick=tick, mode=ORDER[tick % len(ORDER)], binds=counts[tick],
                         ns=[lo, hi], frames=len(times) - 1, display=display_stats(trace, a, b)))
    return rows


def paired(rows):
    by_tick = {row["tick"]: row for row in rows}
    pairs = []
    for tick, a in sorted(by_tick.items()):
        if tick % 2 or tick + 1 not in by_tick:
            continue
        b = by_tick[tick + 1]
        old, new = (a, b) if not a["mode"] else (b, a)
        gaps = distance(old, new)
        pairs.append(dict(ticks=[old["tick"], new["tick"]],
                          rejected=[k for k, v in gaps.items() if v > 1],
                          fps=new["display"]["fps"] - old["display"]["fps"],
                          pct={k: 100 * (new["sums"][i] * old["frames"] /
                                        (old["sums"][i] * new["frames"]) - 1)
                               for k, i in METRICS.items() if old["sums"][i]}))
    return pairs


def stats(pairs):
    if not pairs:
        return dict(pairs=0)
    common = set.intersection(*(set(p["pct"]) for p in pairs))
    return dict(pairs=len(pairs), fps_delta=round(median(p["fps"] for p in pairs), 3),
                fps_higher=sum(p["fps"] > 0 for p in pairs),
                pct={k: round(median(p["pct"][k] for p in pairs), 3) for k in sorted(common)},
                lower={k: sum(p["pct"][k] < 0 for p in pairs) for k in sorted(common)})


def analyze(folder):
    trace = display_stamps((folder / "present").read_text().splitlines())
    counts, boundaries = bindings((folder / "bind").read_text().splitlines())
    with (folder / "counters").open("rb") as stream:
        first = RECORD.unpack(stream.read(RECORD.size))[0]
        stream.seek(-RECORD.size, 2)
        last = RECORD.unpack(stream.read(RECORD.size))[1]
        rows = windows(first, last, trace, counts, boundaries)
        if not rows:
            raise ValueError("No complete shader comparison windows")
        stream.seek(0)
        points = []
        number = 0
        for row in rows:
            a, b = row["ns"]
            points.extend([(a, number, None), (b, number + row["frames"], None)])
            number += row["frames"]
        sums = counters(stream, points)["windows"][::2]
    for row, data in zip(rows, sums):
        row.update(data)
    clocks = [list(map(int, line.split())) for line in (folder / "clocks").read_text().splitlines()]
    window_clocks(folder, clocks, first, rows)
    pairs = paired(rows)
    if not pairs:
        raise ValueError("No complete adjacent pairs")
    summary = dict(all=stats(pairs), matched=stats([p for p in pairs if not p["rejected"]]),
                   old_first=stats([p for p in pairs if p["ticks"][0] < p["ticks"][1]]),
                   new_first=stats([p for p in pairs if p["ticks"][0] > p["ticks"][1]]))
    return dict(summary=summary, pairs=pairs, windows=rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    args = parser.parse_args()
    print(json.dumps(analyze(args.folder), separators=(",", ":")))
