"""Align game frame numbers with SurfaceFlinger and Mali counter timestamps."""
import argparse
import json
import re
from operator import add
from pathlib import Path
from statistics import mean

from fsrun_summary import COUNTERS, RECORD


def display(lines, start, end):
    # The ring overlaps across dumps. Column 2 is actual present time.
    stamps = set()
    for line in lines:
        fields = line.split()
        if len(fields) == 3 and fields[1].isdigit():
            stamp = int(fields[1])
            if 0 < stamp < 2**63 - 1:
                stamps.add(stamp)
    if not stamps or min(stamps) > start or max(stamps) < end:
        raise ValueError("Display trace does not cover the game window")
    times = sorted(t for t in stamps if start <= t < end)
    if len(times) < 2:
        raise ValueError("No display intervals")
    gaps = sorted((b - a) / 1e6 for a, b in zip(times, times[1:]))
    return dict(frames=len(times), fps=round(1e3 / mean(gaps), 3),
                over25_ms=sum(d > 25 for d in gaps), over50_ms=sum(d > 50 for d in gaps),
                p99_ms=round(gaps[(99 * len(gaps) - 1) // 100], 3), max_ms=round(max(gaps), 3))


def counters(stream, points):
    start, lo, _ = points[0]
    end, hi, _ = points[-1]
    windows = [dict(ns=[a[0], b[0]], frames=b[1] - a[1], samples=0, sums=[0] * 512)
               for a, b in zip(points, points[1:])]
    i = 0
    previous = None
    used = 0
    while data := stream.read(RECORD.size):
        if len(data) != RECORD.size:
            raise ValueError("Short GPU sample")
        row = RECORD.unpack(data)
        a, b = row[:2]
        if a >= b or (previous is None and a > start) or (previous is not None and previous != a):
            raise ValueError("Missing or invalid GPU interval")
        previous = b
        if 2 * start <= a + b < 2 * end:
            used += 1
            while a + b >= 2 * windows[i]["ns"][1]:
                i += 1
            window = windows[i]
            window["samples"] += 1
            window["sums"] = list(map(add, window["sums"], row[2:]))
    if not used or previous < end:
        raise ValueError("GPU trace ended too early")
    if any(not w["samples"] for w in windows):
        raise ValueError("Empty GPU interval")
    totals = {key: sum(w["sums"][col - 2] for w in windows) for key, col in COUNTERS.items()}
    return dict(samples=used, per_frame={k: round(v / (hi - lo), 2) for k, v in totals.items()},
                windows=windows)


def summarize(folder):
    lines = (folder / "game").read_text().splitlines()
    points = []
    for line in lines:
        if line.startswith("[matrix-scale] "):
            fields = line.split()
            points.append((int(fields[2]), int(fields[4]), " ".join(fields[5:])))
    with (folder / "counters").open("rb") as stream:
        first = RECORD.unpack(stream.read(RECORD.size))[0]
        # Trim both ends of the 50 s sampling period. Keep complete game windows.
        points = [p for p in points if first + 4e9 <= p[0] <= first + 46e9]
        if len(points) < 20 or any(not (a[0] < b[0] <= a[0] + 2.5e9 and a[1] < b[1])
                                   for a, b in zip(points, points[1:])):
            raise ValueError("Missing game timing samples")
        start, lo, _ = points[0]
        end, hi, _ = points[-1]
        frames = hi - lo
        stream.seek(0)
        gpu = counters(stream, points)
    trace = (folder / "present").read_text().splitlines()
    sf = display(trace, start, end)
    for window in gpu["windows"]:
        window["display"] = display(trace, *window["ns"])
    # Game FPS, submission and wait loggers each have their own ~2 s window.
    # Select by ending frame, report coverage separately from exact frame deltas.
    stats = {}
    rates, draws, skips, max_gaps = [], [], [], []
    for line in lines:
        if line.startswith(("[gpu-submissions] ", "[present-waits] ")):
            f = line.split()
            if not lo < int(f[2]) <= hi:
                continue
            count = int(f[4])
            fields = [(f[5], "per-frame")] if f[0] == "[present-waits]" else [
                ("gpu_total", "total-per-frame"), ("gpu_present", "present-per-frame")]
            for key, name in fields:
                stats.setdefault(key, []).append((count, float(f[f.index(name) + 1])))
        match = re.match(r"\[vk\] t=[\d.]+ frame (\d+) ([\d.]+) fps max (\d+)ms .*?\((\d+) draws, (\d+) skipped", line)
        if match and lo < int(match[1]) <= hi:
            rates.append(float(match[2]))
            max_gaps.append(int(match[3]))
            draws.append(int(match[4]))
            skips.append(int(match[5]))
    if not rates or "gpu_total" not in stats:
        raise ValueError("Missing game or submission statistics")
    averages = {}
    for key, values in stats.items():
        n = sum(count for count, _ in values)
        averages[key] = dict(frames=n, ms=round(sum(c * v for c, v in values) / n, 3))
    clocks = [list(map(int, line.split())) for line in (folder / "clocks").read_text().splitlines()]
    clocks = [row for row in clocks if 100 <= row[0] < 140]
    return dict(window_ns=[start, end], frame_range=[lo, hi], frames=frames,
                fps=round(frames * 1e9 / (end - start), 3), display=sf,
                scale=sorted({p[2] for p in points}), gpu=gpu, timings=averages,
                game=dict(windows=len(rates), min_fps=min(rates), max_ms=max(max_gaps),
                          draws=sum(draws), skipped=sum(skips)),
                clocks_100_140=dict(samples=len(clocks), gpu_mhz=round(mean(r[3] for r in clocks) / 1e6, 1),
                                    util=round(mean(r[4] for r in clocks), 1),
                                    ddr_mhz=round(mean(r[5] for r in clocks) / 1e6, 1),
                                    big_limit_mhz=round(mean(r[6] for r in clocks) / 1e3),
                                    cpu_pll_c=round(mean(r[7] for r in clocks) / 1000, 1)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--windows", type=Path, help="save all 512 counter sums per game interval")
    args = parser.parse_args()
    result = summarize(args.folder)
    windows = result["gpu"].pop("windows")
    if args.windows:
        args.windows.write_text(json.dumps(windows, separators=(",", ":")) + "\n")
    print(json.dumps(result, indent=2))
