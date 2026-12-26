"""Compare steady game windows without reusing samples or reversing their order."""
import argparse
import json
from collections import Counter
from pathlib import Path
from statistics import median


# Screening tolerances for short windows, not hardware equivalence guarantees.
CLOCK_GAPS = {"big_limit_mhz": 100, "gpu_mhz": 32, "ddr_mhz": 400, "cpu_pll_c": 2}
LOAD_GAP = 0.02
# Counter sums in world_summary omit the two timestamp words.
LOAD = {"triangles": 134, "fragment_threads": 453}
COST = {"gpu": 4, "fragment": 48, "tiler": 132, "position_wait": 192,
        "external_reads": 288, "vary_stall": 497, "lsc_stall": 500}
UNIT_COST = {"fragment_per_thread": (COST["fragment"], LOAD["fragment_threads"]),
             "tiler_per_triangle": (COST["tiler"], LOAD["triangles"]),
             "position_wait_per_warp": (COST["position_wait"], 149)}


def distance(a, b):
    gaps = {k: abs(a["clocks"][k] - b["clocks"][k]) / limit
            for k, limit in CLOCK_GAPS.items()}
    for name, index in LOAD.items():
        x, y = (w["sums"][index] / w["frames"] for w in (a, b))
        gaps[name] = abs(x - y) / max(x, y) / LOAD_GAP if max(x, y) else 0
    return gaps


def match(old, new):
    # Maximize the number of non-crossing pairs. Break ties by normalized distance.
    rejected = Counter()
    prev = [(0, 0, ())] * (len(new) + 1)
    for i, a in enumerate(old):
        row = [prev[0]]
        for j, b in enumerate(new):
            gaps = distance(a, b)
            reasons = [name for name, gap in gaps.items() if gap > 1]
            best = min(row[j], prev[j + 1])
            if reasons:
                rejected.update(reasons)
            else:
                count, cost, pairs = prev[j]
                best = min(best, (count - 1, cost + sum(gaps.values()), pairs + ((i, j),)))
            row.append(best)
        prev = row
    return prev[-1][2], dict(rejected)


def compare(old, new):
    for windows in (old, new):
        last = 0
        for w in windows:
            a, b = w["ns"]
            if a < last or b <= a or w["frames"] <= 0 or w["samples"] <= 0 or len(w["sums"]) != 512:
                raise ValueError("Invalid interval or counter data")
            if not w.get("clocks", {}).get("samples"):
                raise ValueError("Need window clocks from world_summary.py")
            last = b
    pairs, rejected = match(old, new)
    result = dict(windows=[len(old), len(new)], clock_tolerances=CLOCK_GAPS,
                  load_tolerance=LOAD_GAP, rejected_combinations=rejected, pairs=pairs)
    if not pairs:
        return result
    result["median_display_fps_delta"] = round(median(
        new[j]["display"]["fps"] - old[i]["display"]["fps"] for i, j in pairs), 3)

    def delta(index, denominator=None):
        ratios = []
        for i, j in pairs:
            a, b = old[i], new[j]
            x, y = (w["frames"] if denominator is None else w["sums"][denominator]
                    for w in (a, b))
            if not a["sums"][index] or not x or not y:
                return None
            ratios.append((b["sums"][index] / y) / (a["sums"][index] / x) - 1)
        return round(median(ratios) * 100, 3)

    result["median_per_frame_pct"] = {k: delta(v) for k, v in {**LOAD, **COST}.items()}
    result["median_per_unit_pct"] = {k: delta(*v) for k, v in UNIT_COST.items()}
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("old", type=Path)
    parser.add_argument("new", type=Path)
    args = parser.parse_args()
    print(json.dumps(compare(json.loads(args.old.read_text()), json.loads(args.new.read_text())),
                     indent=2))
