"""Split G2 counter_timeline samples at the replay tool's GPU-idle markers."""

import argparse
import json
from pathlib import Path
from statistics import median

from fsrun_summary import COUNTERS, RECORD


def intervals(lines, loops):
    if loops < 2:
        raise ValueError("Need at least two iterations of one presented frame")
    markers = []
    for line in lines:
        if "FATAL" in line or "VK_ERROR_DEVICE_LOST" in line:
            raise ValueError(line.strip())
        if line.startswith("G2_REPLAY "):
            _, phase, stamp = line.split()
            markers.append((phase, int(stamp)))
    if [m[0] for m in markers] != ["present", "restored"] * (loops - 1) + ["present"]:
        raise ValueError("Expected one present per loop, with a restore between presents")
    # The first frame includes initialisation. The last one has no trailing restore.
    for (phase, start), (_, end) in zip(markers, markers[1:]):
        if end <= start:
            raise ValueError("Non-monotonic replay clock")
        yield dict(phase="restore" if phase == "present" else "frame", start=start, end=end,
                   samples=0, totals=dict.fromkeys(COUNTERS, 0))


def split(windows, stream):
    i = 0
    previous = None
    for data in iter(lambda: stream.read(RECORD.size), b""):
        if len(data) != RECORD.size:
            raise ValueError("Truncated counter record")
        row = RECORD.unpack(data)
        start, end = row[:2]
        if end <= start or (previous is not None and previous != start):
            raise ValueError("Discontinuous counter timestamps")
        if previous is None and start > windows[0]["start"]:
            raise ValueError("Sampling started too late")
        previous = end
        # Each marker follows GPU idle and precedes a 2 ms quiet period. Keep the
        # sample straddling it with the work that just finished.
        while i < len(windows) and start >= windows[i]["end"]:
            i += 1
        if i == len(windows) or start < windows[i]["start"]:
            continue
        w = windows[i]
        if end - w["end"] > 2_000_000:
            raise ValueError("Sample extends beyond the idle guard")
        w["samples"] += 1
        for name, offset in COUNTERS.items():
            w["totals"][name] += row[offset]
    if not previous or previous < windows[-1]["end"] or any(not w["samples"] for w in windows):
        raise ValueError("Missing replay samples")
    return {phase: {k: median(w["totals"][k] for w in windows if w["phase"] == phase)
                    for k in COUNTERS} for phase in ("frame", "restore")}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("counters", type=Path)
    parser.add_argument("--loops", type=int, required=True)
    args = parser.parse_args()
    with args.log.open(errors="replace") as log:
        windows = list(intervals(log, args.loops))
    with args.counters.open("rb") as counters:
        summary = split(windows, counters)
    print(json.dumps(dict(medians=summary, windows=windows)))


if __name__ == "__main__":
    main()
