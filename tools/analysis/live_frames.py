"""Measure a fixed setting, indirect tasks (6), empty draws (7) or early varying shading (8).

Run steady or sample as the app and record overlapping --latency dumps as shell, in parallel.
Read either on device or after sync. Only Python's standard library is needed.
"""
import argparse
from collections import Counter
from contextlib import ExitStack
import json
import math
import mmap
from pathlib import Path
import re
import statistics
import struct
import subprocess
import time


RECORD = struct.Struct("<514Q")
ORDER = (0, 1, 1, 0, 1, 0, 0, 1)
STEADY = (None,) * len(ORDER)
# Mali G2.xml block indices plus two timestamps. Per-core events are summed
# over all cores and can overlap. They are not elapsed GPU cycles.
COUNTERS = {
    "gpu_per_frame": 6, "gpu_iter_active_per_frame": 8,
    "compute_per_frame": 34, "fragment_per_frame": 50,
    "compute_jobs_per_present": 35, "fragment_jobs_per_present": 51,
    "tiler_jobs_per_present": 67, "tiler_active_per_present": 134,
    "triangles_per_present": 136, "visible_primitives_per_present": 141,
    "position_warps_per_frame": 151, "varying_warps_per_frame": 166,
    "position_wait_per_frame": 194, "visible_dvs_per_frame": 201,
    "compute_warps_per_frame": 410, "fragment_warps_per_frame": 395,
    "partial_quads_per_frame": 396, "raster_quads_per_frame": 397,
    "early_zs_killed_quads_per_frame": 400, "late_zs_tests_per_frame": 401,
    "late_zs_kills_per_frame": 402, "vary_stalled_per_frame": 499,
    "vary_slots_32_per_frame": 436, "vary_slots_16_per_frame": 437,
    "dvs_warps_per_frame": 492, "icache_starved_per_frame": 418,
    "core_active_per_frame": 412, "tex_starved_per_frame": 424,
    "tex_input_flits_per_frame": 421, "tex_tfch_stalled_per_frame": 423,
    "tex_stalled_per_frame": 498, "lsc_stalled_per_frame": 502,
    "ls_read_short_per_frame": 431, "lsc_read_beats_per_frame": 442,
    "lsc_external_read_beats_per_frame": 443, "lsc_write_beats_per_frame": 447,
    "tex_external_read_beats_per_frame": 445, "l2_external_read_beats_per_frame": 290,
    "l2_external_write_beats_per_frame": 305, "l2_ar_stalled_per_frame": 291,
}


def mark():
    return [time.monotonic_ns(), time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW),
            int(Path("/sys/devices/system/cpu/cpufreq/policy8/scaling_max_freq").read_text()),
            int(Path("/sys/class/power_supply/battery/temp").read_text())]


def check_mapping(pid, live):
    info = live.stat()
    for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
        fields = line.split(maxsplit=5)
        if len(fields) == 6 and int(fields[4]) == info.st_ino and fields[1].endswith("s"):
            path = Path(fields[5])
            if path.is_file() and path.samefile(live):
                return
    raise ValueError("Game is not using this live file")


def process_start(pid):
    # The comm field can contain spaces and ')' characters. State and starttime
    # are fields 3 and 22, counting from the beginning of /proc/PID/stat.
    try:
        fields = Path(f"/proc/{pid}/stat").read_text(errors="replace").rsplit(")", 1)[1].split()
    except FileNotFoundError as exc:
        raise RuntimeError(f"Game process {pid} exited") from exc
    if fields[0] in ("Z", "X", "x"):
        raise RuntimeError(f"Game process {pid} exited")
    return int(fields[19])


DEVFREQ = ("gpufreq_core", "gpufreq_top", "ddr_devfreq")


def sample_frequencies(start_ns, readings):
    deadline = start_ns + 2_000_000_000
    while (now := time.monotonic_ns()) < deadline:
        row = {}
        for domain in DEVFREQ:
            try:
                value = int((Path("/sys/class/devfreq") / domain / "cur_freq").read_text())
            except (OSError, ValueError):
                continue
            if value > 0:
                row[domain] = value
        readings.append([now, row])
        delay = min(deadline, now + 100_000_000) - time.monotonic_ns()
        if delay > 0:
            time.sleep(delay / 1e9)


def sample(folder, live, pid, sampler, slot=6, *, devfreq=False):
    order = STEADY if slot is None else ORDER
    windows = []
    readings = []
    with ExitStack() as stack:
        if slot is None:
            started = process_start(pid)
        else:
            check_mapping(pid, live)
            offset = slot * 4
            f = stack.enter_context(live.open("r+b"))
            data = stack.enter_context(mmap.mmap(f.fileno(), 256))
            original, = struct.unpack_from("<i", data, offset)
        out = stack.enter_context((folder / "perf.bin").open("xb"))
        log = stack.enter_context((folder / "perf.log").open("x"))
        proc = subprocess.Popen([sampler, "5000", "21500"], stdout=out, stderr=log)
        try:
            for mode in order:
                if slot is not None:
                    struct.pack_into("<i", data, offset, mode)
                time.sleep(0.45)
                start = mark()
                if devfreq:
                    sample_frequencies(start[0], readings)
                else:
                    time.sleep(2)
                end = mark()
                if proc.poll() is not None:
                    raise RuntimeError("Counter stopped")
                if slot is None:
                    if process_start(pid) != started:
                        raise RuntimeError("Game process changed")
                elif struct.unpack_from("<i", data, offset)[0] != mode:
                    raise RuntimeError("Live slot changed")
                windows.append([mode, start, end])
        finally:
            if slot is not None:
                struct.pack_into("<i", data, offset, original)
            if len(windows) != len(order) and proc.poll() is None:
                proc.terminate()
            status = proc.wait()
        if status:
            raise RuntimeError(f"counter_timeline exited with {status}")
    if slot is None:
        if process_start(pid) != started:
            raise RuntimeError("Game process changed")
    else:
        check_mapping(pid, live)
    (folder / "slot.json").write_text(json.dumps(slot))
    (folder / "windows.json").write_text(json.dumps(windows))
    if devfreq:
        (folder / "devfreq.json").write_text(json.dumps(readings))


def presents(folder, *, periods=None, ready=None):
    files = sorted(folder.glob("*.sf"), key=lambda p: int(p.stem))
    layers = folder / "list"
    if layers.exists():
        names = layers.read_text().splitlines()
        if len(names) != len(files) or len(set(names)) != 1 or not all(names):
            raise ValueError("Missing or changed SurfaceFlinger layer")
    seen = set()
    previous = None
    for path in files:
        lines = path.read_text().splitlines()
        if periods is not None:
            header = lines[0].strip() if lines else ""
            if not header.isdecimal() or not 0 < int(header) < 2**63:
                raise ValueError(f"Invalid SurfaceFlinger refresh period at {path}")
            periods[path.name] = int(header)
        current = set()
        for line in lines:
            fields = line.split()
            if len(fields) != 3 or not 0 < (stamp := int(fields[1])) < 2**62:
                continue
            current.add(stamp)
            # FrameTracker dumps desired, actual and frame-ready timestamps.
            # A pending fence may resolve in a later, overlapping dump.
            if ready is not None and fields[2].isdecimal():
                value = int(fields[2])
                if 0 < value <= stamp:
                    if ready.setdefault(stamp, value) != value:
                        ready[stamp] = None
        if not current or (previous is not None and previous.isdisjoint(current)):
            raise ValueError(f"Empty or non-overlapping SurfaceFlinger history at {path}")
        seen.update(current)
        previous = current
    if not seen:
        raise ValueError("Missing SurfaceFlinger history")
    return sorted(seen)


def positive_fps(value):
    fps = float(value)
    if not math.isfinite(fps) or fps <= 0:
        raise ValueError("Expected a finite positive target FPS")
    return fps


def cadence(mode, intervals_ns, periods):
    """Pool only consecutive presents inside measured windows of this mode."""
    times = sorted(intervals_ns)
    n = len(times)
    result = dict(mode=mode, intervals=n, fps=n * 1e9 / sum(times),
                  p99_ms=times[int(.99 * (n - 1))] / 1e6,
                  max_ms=times[-1] / 1e6,
                  over20_pct=100 * sum(t > 20_000_000 for t in times) / n)
    # A header describes the current refresh period, not every timestamp in
    # its history. Don't assign intervals to ticks if the display switched.
    if len(set(periods.values())) == 1:
        period = next(iter(periods.values()))
        result["refresh_intervals"] = Counter(str((t + period // 2) // period) for t in times)
    return result


def layer_timing(mode, windows, ready, cycles, target_fps):
    """Only compare the same pair of layer buffers, never across a missing row."""
    total = elapsed = long = valid = long_valid = long_ready = 0
    latency = []
    growth = []
    for t in windows:
        total += len(t) - 1
        elapsed += t[-1] - t[0]
        latency.extend(p - ready[p] for p in t if ready.get(p))
        for a, b in zip(t, t[1:]):
            late = b - a > 20_000_000
            long += late
            x, y = ready.get(a), ready.get(b)
            if not x or not y or y <= x:
                continue
            valid += 1
            if late:
                long_valid += 1
                long_ready += y - x > 20_000_000
                growth.append((b - y) - (a - x))

    # Device-wide counters include the compositor and any other GPU work.
    return dict(mode=mode, intervals=total, ready_pairs=valid,
                present_over20=long, present_over20_with_ready=long_valid,
                both_over20=long_ready,
                ready_to_present_ms=statistics.median(latency) / 1e6 if latency else None,
                long_gap_delay_change_ms=statistics.median(growth) / 1e6 if growth else None,
                gpu_cycles_per_present=cycles / total,
                gpu_cycles_per_second=cycles * 1e9 / elapsed,
                gpu_cycles_per_second_at_target=cycles * target_fps / total)


def longest_interval(t, gaps, counts, a, b):
    """Report work observed between two presents, including background GPU work."""
    i = gaps.index(max(gaps))
    start, end = t[i:i+2]
    # Interpolate MONOTONIC_RAW across the window. Compare doubled timestamps
    # to assign whole counter samples by midpoint, just as for the window.
    def raw2(stamp):
        return 2*a[1] + 2*(stamp-a[0])*(b[1]-a[1]) // (b[0]-a[0])

    lo, hi = raw2(start), raw2(end)
    rows = [r for r in counts if lo < r[0] < hi]
    result = dict(start_ns=start, end_ns=end, duration_ms=(end-start)/1e6, samples=len(rows))
    keys = ("gpu_per_frame", "compute_jobs_per_present", "fragment_jobs_per_present")
    for name, key in zip(("gpu_cycles", "compute_jobs", "fragment_jobs"), keys):
        column = tuple(COUNTERS).index(key) + 1
        result[name] = sum(r[column] for r in rows) if rows else None
    return result


def counter_ratios(totals):
    """Use raw event totals so each ratio is weighted by its own denominator."""
    quads = totals["raster_quads_per_frame"]
    tests = totals["late_zs_tests_per_frame"]
    active = totals["core_active_per_frame"]
    return dict(partial_quads_pct=100*totals["partial_quads_per_frame"]/quads if quads else None,
                early_kill_per_raster_pct=100*totals["early_zs_killed_quads_per_frame"]/quads if quads else None,
                late_kill_per_test_pct=100*totals["late_zs_kills_per_frame"]/tests if tests else None,
                vary_per_kcycle=1000*totals["vary_stalled_per_frame"]/active if active else None)


def summarize(folder, *, fixed_view=False, target_fps=None):
    periods = None
    if target_fps is not None:
        target_fps = positive_fps(target_fps)
        periods = {}
    ready = {} if periods is not None else None
    times = presents(folder / "win", periods=periods, ready=ready)
    windows = json.loads((folder / "windows.json").read_text())
    slot_file = folder / "slot.json"
    slot = json.loads(slot_file.read_text()) if slot_file.exists() else 6
    order = STEADY if slot is None else ORDER
    if tuple(w[0] for w in windows) != order:
        raise ValueError("Incomplete steady sequence" if slot is None else "Incomplete A/B sequence")
    # Midpoint in twice raw ns. Keep only the counters we will sum.
    counts = [(v[0]+v[1], *(v[i] for i in COUNTERS.values())) for v in
              RECORD.iter_unpack((folder / "perf.bin").read_bytes())]
    status = re.search(r"(\d+) samples, (\d+) lost", (folder / "perf.log").read_text())
    if not counts or not status or tuple(map(int, status.groups())) != (len(counts), 0):
        raise ValueError("Missing or lost counter samples")
    if any(a[0] >= b[0] for a, b in zip(counts, counts[1:])):
        raise ValueError("Invalid counter timestamps")
    runs = []
    intervals = {mode: [] for mode in order}
    layer_windows = {mode: [] for mode in order}
    mode_totals = {mode: Counter() for mode in order}
    longest = []
    freq_file = folder / "devfreq.json"
    readings = json.loads(freq_file.read_text()) if freq_file.exists() else None
    last = times[0]
    for mode, a, b in windows:
        if not last <= a[0] < b[0] <= times[-1]:
            raise ValueError("Overlapping windows or missing present times")
        last = b[0]
        t = [v for v in times if a[0] < v < b[0]]
        if len(t) < 2:
            raise ValueError("No complete present interval")
        # Present timestamps use CLOCK_MONOTONIC. Convert each end separately.
        lo, hi = 2*(t[0]+a[1]-a[0]), 2*(t[-1]+b[1]-b[0])
        c = [v for v in counts if lo < v[0] < hi]
        if not c or counts[0][0] > lo or counts[-1][0] < hi:
            raise ValueError("Incomplete counter coverage")
        totals = {key: sum(v[i] for v in c) for i, key in enumerate(COUNTERS, 1)}
        mode_totals[mode].update(totals)
        gaps = [r-l for l, r in zip(t, t[1:])]
        if periods is not None:
            intervals[mode].extend(gaps)
            layer_windows[mode].append(t)
            longest.append(longest_interval(t, gaps, counts, a, b))
        d = sorted(gap / 1e6 for gap in gaps)
        n = len(d)
        runs.append(dict(mode=mode, intervals=n, fps=n*1e9/(t[-1]-t[0]),
                         p95_ms=d[int(.95*(n-1))], over20_pct=100*sum(x > 20 for x in d)/n,
                         cpu_max_khz=[a[2], b[2]], battery_deci_c=[a[3], b[3]],
                         **{key: value/n for key, value in totals.items()}, **counter_ratios(totals)))
        if readings is not None:
            rows = [row for stamp, row in readings if t[0] <= stamp <= t[-1]]
            if not rows:
                raise ValueError("Missing devfreq samples in measured window")
            runs[-1]["devfreq_hz_counts"] = {
                key: Counter(str(row[key]) for row in rows if key in row) for key in DEVFREQ
            }
    # Compositor updates may continue at display rate even while the game
    # renders fewer frames. Reject the whole comparison, never just one mode.
    if fixed_view:
        for key in ("compute_jobs_per_present", "fragment_jobs_per_present"):
            typical = statistics.median(r[key] for r in runs)
            if typical >= 1 and any(abs(r[key] - typical) > 0.2 * typical for r in runs):
                raise ValueError(f"Unstable fixed view: {key} differs by more than 20%")
    keys = ("fps", "p95_ms", "over20_pct", *COUNTERS)
    medians = [{k: statistics.median(r[k] for r in runs if r["mode"] == m) for k in keys}
               for m in dict.fromkeys(order)]
    result = dict(medians=medians, runs=runs, samples=len(counts), slot=slot,
                  counter_ratios=[dict(mode=mode, **counter_ratios(total))
                                  for mode, total in mode_totals.items()])
    if periods is not None:
        # SurfaceFlinger reports whole nanoseconds, e.g. 16666667 for 60 Hz.
        limit = 1e9 / target_fps + 0.5
        result["refresh"] = dict(target_fps=target_fps, min_hz=1e9 / max(periods.values()),
                                 period_ns_counts=Counter(map(str, periods.values())),
                                 below_target=[name for name, ns in periods.items() if ns > limit])
        result["refresh"]["cadence"] = [cadence(mode, gaps, periods) for mode, gaps in intervals.items()]
        result["refresh"]["layer_timing"] = [
            layer_timing(mode, group, ready, mode_totals[mode]["gpu_per_frame"], target_fps)
            for mode, group in layer_windows.items()]
        result["refresh"]["longest_intervals"] = longest
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="op", required=True)
    record = sub.add_parser("sample")
    record.add_argument("folder", type=Path)
    record.add_argument("live", type=Path)
    record.add_argument("pid", type=int)
    record.add_argument("sampler", type=Path)
    record.add_argument("--slot", type=int, choices=(6, 7, 8), default=6,
                        help="slot 8 requires PANVK_G2_IDVS_EARLY=0 before startup")
    steady = sub.add_parser("steady", help="record eight windows without changing any live setting")
    steady.add_argument("folder", type=Path)
    steady.add_argument("pid", type=int)
    steady.add_argument("sampler", type=Path)
    for command in (record, steady):
        command.add_argument("--devfreq", action="store_true",
                             help="sample readable GPU and DDR current frequencies every 100 ms")
    read = sub.add_parser("read")
    read.add_argument("folder", type=Path)
    read.add_argument("--fixed-view", action="store_true",
                      help="reject runs with inconsistent GPU job counts per present")
    read.add_argument("--target-fps", type=positive_fps,
                      help="report display refresh periods and exit 1 after printing the summary "
                           "if any dump reports a refresh rate below the target")
    args = parser.parse_args()
    if args.op == "sample":
        sample(args.folder, args.live, args.pid, args.sampler.resolve(), args.slot, devfreq=args.devfreq)
    elif args.op == "steady":
        sample(args.folder, None, args.pid, args.sampler.resolve(), None, devfreq=args.devfreq)
    else:
        result = summarize(args.folder, fixed_view=args.fixed_view, target_fps=args.target_fps)
        print(json.dumps(result, indent=2))
        if args.target_fps is not None and (bad := result["refresh"]["below_target"]):
            raise SystemExit(f"SurfaceFlinger refresh below {args.target_fps:g} fps in "
                             f"{len(bad)} dump(s), starting at {bad[0]} "
                             f"(minimum {result['refresh']['min_hz']:.6g} Hz)")
