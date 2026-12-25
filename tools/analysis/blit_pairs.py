"""Compare alternating pairs of vulkan_blit_layers runs against counter_timeline."""
import argparse
from bisect import bisect_right, bisect_left
import json
from pathlib import Path
import re
from statistics import median
import struct

RECORD = struct.Struct("<514Q")
COUNTERS = {"gpu": 6, "fragment": 50, "fragment_jobs": 51,
            "warps": 395, "quads": 397, "texture_reads": 445}


def runs(path, old, new):
    lines = iter(path.read_text().splitlines())
    result = []
    last = 0
    iterations = None
    for version in lines:
        if version not in (old, new):
            raise ValueError(f"Unexpected driver label {version!r}")
        for name in ("nearest", "linear"):
            check = next(lines, "")
            if check != f"filter={name} pixels=4608000 bad_pixels=0":
                raise ValueError(f"Missing or failed {name} verification")
            fields = dict(v.split("=", 1) for v in next(lines, "").split())
            n = int(fields.get("iterations", 0))
            if not n or (iterations is not None and iterations != n) or fields.get("filter") != name:
                raise ValueError("Missing or mismatched timing run")
            iterations = n
            a, b = int(fields["start_raw_ns"]), int(fields["end_raw_ns"])
            if not last <= a < b:
                raise ValueError("Invalid or overlapping timing intervals")
            last = b
            result.append(dict(version=version, filter=name, start=a, end=b,
                               iterations=n, submit_wait_us=(b-a)/(1000*n)))
    if not result or len(result) % 4:
        raise ValueError("Incomplete pair")
    return result


def attach(rows, path):
    status = re.search(r"(\d+) samples, (\d+) lost", path.with_suffix(".log").read_text())
    samples = [(r[0]+r[1], *(r[i] for i in COUNTERS.values()))
               for r in RECORD.iter_unpack(path.read_bytes())]
    if not samples or not status or tuple(map(int, status.groups())) != (len(samples), 0):
        raise ValueError(f"Missing or lost samples in {path}")
    times = [s[0] for s in samples]
    if any(a >= b for a, b in zip(times, times[1:])):
        raise ValueError("Invalid sample order")
    for row in rows:
        lo, hi = 2*row["start"], 2*row["end"]
        if times[0] > lo or times[-1] < hi:
            continue
        if "jobs" in row:
            raise ValueError("Duplicate counter coverage")
        window = samples[bisect_right(times, lo):bisect_left(times, hi)]
        totals = {k: sum(s[i] for s in window) for i, k in enumerate(COUNTERS, 1)}
        jobs = totals.pop("fragment_jobs")
        if not jobs:
            raise ValueError("No fragment jobs in timing interval")
        row.update(jobs=jobs, samples=len(window))
        row.update({k+"_per_job": v/jobs for k, v in totals.items()})


def compare(folder, old, new):
    if old == new:
        raise ValueError("Need two different driver labels")
    rows = runs(folder/"pairs.log", old, new)
    for path in sorted(folder.glob("perf*.bin")):
        attach(rows, path)
    result = {}
    for name in ("nearest", "linear"):
        subset = [r for r in rows if r["filter"] == name]
        pairs = []
        for i in range(0, len(subset), 2):
            pair = {r["version"]: r for r in subset[i:i+2]}
            if len(pair) != 2:
                raise ValueError("Consecutive runs must use different drivers within a pair")
            pairs.append((pair[old], pair[new]))
        result[name] = {}
        for key in ("submit_wait_us", "gpu_per_job", "fragment_per_job"):
            complete = [(a[key], b[key]) for a, b in pairs if key in a and key in b]
            if not complete:
                continue
            delta = [100*(b/a-1) for a, b in complete]
            result[name][key] = dict(pairs=len(delta), lower=sum(d < 0 for d in delta),
                                     old=median(a for a, b in complete),
                                     new=median(b for a, b in complete),
                                     paired_pct=median(delta))
    return dict(old=old, new=new, summary=result, windows=rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("old")
    parser.add_argument("new")
    args = parser.parse_args()
    print(json.dumps(compare(args.folder, args.old, args.new), indent=2))
