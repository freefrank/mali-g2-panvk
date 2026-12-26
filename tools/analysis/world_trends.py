"""Relate display cadence to GPU costs within each continuous game run."""
import argparse
import json
from math import sqrt
from pathlib import Path
from statistics import StatisticsError, correlation

from world_compare import COST, LOAD, UNIT_COST


def pearson(x, y):
    try:
        return correlation(x, y)
    except StatisticsError:
        return None


def association(x, y, load):
    def differences(values):
        return [b - a for a, b in zip(values, values[1:])]

    def rounded(r):
        return None if r is None else round(r, 3)

    xy = pearson(x, y)
    xl, yl = pearson(x, load), pearson(y, load)
    partial = None
    if None not in (xy, xl, yl) and max(abs(xl), abs(yl)) < 1 - 1e-12:
        partial = (xy - xl * yl) / sqrt((1 - xl * xl) * (1 - yl * yl))
    return dict(raw=rounded(xy), adjacent=rounded(pearson(differences(x), differences(y))),
                controlling_triangles_per_frame=rounded(partial))


def trends(windows):
    if len(windows) < 4:
        raise ValueError("Need at least four consecutive windows")
    fps, late = [], []
    intervals = over25 = 0
    crossings = "incoming_gap_ns" in windows[0]["display"]
    previous = None
    for w in windows:
        a, b = w["ns"]
        if (previous is not None and a != previous) or b <= a:
            raise ValueError("Non-contiguous or reversed interval")
        if w["frames"] <= 0 or w["samples"] <= 0 or len(w["sums"]) != 512:
            raise ValueError("Invalid interval or counter data")
        d = w["display"]
        count = d["frames"] - 1
        slow = d["over25_ms"]
        gap = d.get("incoming_gap_ns")
        if (crossings != ("incoming_gap_ns" in d) or
                (gap is not None) != (crossings and previous is not None) or
                count < 1 or not 0 <= slow <= count):
            raise ValueError("Inconsistent display data")
        if gap is not None:
            if gap <= 0:
                raise ValueError("Invalid crossing interval")
            count += 1
            slow += gap > 25_000_000
        intervals += count
        over25 += slow
        fps.append(d["fps"])
        late.append(slow / count)
        previous = b

    metrics = {name: [w["sums"][k] / w["frames"] for w in windows]
               for name, k in {**LOAD, **COST}.items()}
    for name, (k, denominator) in UNIT_COST.items():
        if all(w["sums"][denominator] for w in windows):
            metrics[name] = [w["sums"][k] / w["sums"][denominator] for w in windows]

    def report(values):
        return {name: association(series, values, metrics["triangles"])
                for name, series in metrics.items()}

    return dict(windows=len(windows), includes_crossings=crossings,
                intervals=intervals, over25_ms=over25,
                display_fps=report(fps), over25_fraction=report(late))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("windows", type=Path, nargs="+")
    args = parser.parse_args()
    print(json.dumps({str(p): trends(json.loads(p.read_text())) for p in args.windows},
                     indent=2, allow_nan=False))
