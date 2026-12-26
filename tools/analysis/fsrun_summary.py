"""Summarize labeled FSRUN_WINDOW runs and a Mali G2 counter_timeline stream."""
import argparse
import json
import re
import statistics
import struct
from bisect import bisect_left, bisect_right
from collections import defaultdict
from operator import add
from pathlib import Path


# Two timestamps followed by four 128-counter blocks, Mali G2.xml order.
COUNTERS = {
    "GPU_ACTIVE": 6, "ITER_COMP_ACTIVE": 34, "EXEC_CORE_ACTIVE": 412,
    "ITER_COMP_JOB_COMPLETED": 35, "ITER_COMP_TASK_COMPLETED": 36, "COMPUTE_WARPS": 410,
    "ITER_FRAG_ACTIVE": 50, "TILER_ACTIVE": 134, "TRIANGLES": 136,
    "FRAG_WARPS": 395, "FRAG_PARTIAL_QUADS_RAST": 396, "FRAG_QUADS_RAST": 397,
    "FRAG_QUADS_EZS_KILL": 400, "FRAG_PTILES": 404,
    "QUAD_FPK_KILLER": 406, "CALL_BLEND_SHADER": 420, "BLEND_ISSUE": 493,
    "POS_SHADER_WARPS": 151, "PRIMASSY_POS_SHADER_WAIT": 194,
    "PRIM_VISIBLE_DVS": 201, "DVS_WARPS": 492,
    "VARY_SLOT_32": 436, "VARY_SLOT_16": 437, "EXEC_MSG_STALLED_VARY": 499,
    "BEATS_RD_LSC": 442, "BEATS_RD_LSC_EXT": 443, "BEATS_WR_LSC": 447,
    "L2_EXT_READ_BEATS": 290, "L2_EXT_AR_STALL": 291,
    "L2_EXT_WRITE_BEATS": 305, "L2_EXT_W_STALL": 306,
    "EXEC_INSTR_FMA": 413, "EXEC_INSTR_CVT": 414, "EXEC_STARVE_ICACHE": 418,
    "TEX_MSGI_NUM_FLITS": 421, "TEX_DFCH_CLK_STALLED": 422, "TEX_TFCH_CLK_STALLED": 423,
    "TEX_TFCH_STARVED_PENDING_DATA_FETCH": 424, "BEATS_RD_TEX": 444,
    "BEATS_RD_TEX_EXT": 445, "EXEC_MSG_STALLED_TEX": 498, "EXEC_MSG_STALLED_LSC": 502,
}
RECORD = struct.Struct("<514Q")


def windows(lines, skip, graphics=False, *, targets=None):
    if targets not in (None, "mixed") and targets not in range(1, 9):
        raise ValueError("--targets must be mixed or between 1 and 8")
    expected_rt = int(graphics) if targets is None else targets
    pending = None
    last = 0
    target_counts = {}
    hashes = {}
    runs = []
    for line in lines:
        if "FSRUN_WINDOW" in line:
            match = re.fullmatch(r"(?:(\S+) )?(\S+) FSRUN_WINDOW start_ns=(\d+) end_ns=(\d+)", line.strip())
            if pending or not match:
                raise ValueError(f"Invalid or unpaired window: {line.strip()}")
            case, mode, start, end = match.groups()
            pending = case or "default", mode, int(start), int(end)
        elif line.startswith("FSRUN_RESULT "):
            if not pending:
                raise ValueError("Result without window")
            case, mode, start, end = pending
            pending = None
            if start < last or start >= end:
                raise ValueError("Out-of-order or overlapping windows")
            last = end
            fields = dict(re.findall(r"(\w+)=(\S+)", line))
            frames, passes = int(fields["frames"]), int(fields["passes"])
            rt = int(fields["rt"])
            if targets == "mixed":
                if rt not in range(1, 9):
                    raise ValueError(f"Expected 1 to 8 colour targets for {case} {mode}")
                base = re.sub(r"@[1-9][0-9]*$", "", case)
                expected_rt = target_counts.setdefault(base, rt)
            if frames < 1 or passes < 1 or rt != expected_rt:
                raise ValueError(f"Expected a nonempty run with rt={expected_rt} for {case} {mode}")
            if skip:
                skip -= 1
                continue
            if hashes.setdefault(case, fields["hash"]) != fields["hash"]:
                raise ValueError(f"Output hash mismatch for {case} {mode}")
            runs.append(dict(case=case, mode=mode, start=start, end=end,
                             hash=fields["hash"], submit_us=int(fields["frame_us"]),
                             frames=frames, passes=passes, dispatches=frames * passes, samples=0,
                             totals=dict.fromkeys(COUNTERS, 0)))
    if pending or not runs:
        raise ValueError("Incomplete log or no measured runs")
    return runs


def paired_runs(runs, baseline, end, *, allow_empty_sessions=False):
    cases = defaultdict(list)
    for run in runs:
        cases[run["case"]].append(run)
    kept, comparisons = [], []
    for case, group in sorted(cases.items()):
        modes = {r["mode"] for r in group} - {baseline}
        if len(modes) != 1 or len(group) % 2:
            raise ValueError(f"Expected pairs of two modes for {case}")
        variant = modes.pop()
        if len({(r["frames"], r["passes"]) for r in group}) != 1:
            raise ValueError(f"Unequal workload for {case}")
        deltas = []
        by_first = defaultdict(list)
        gaps = []
        for i in range(0, len(group), 2):
            a, b = group[i:i+2]
            if a["mode"] == b["mode"]:
                raise ValueError(f"Repeated mode in pair for {case}")
            if b["end"] > end:
                continue
            kept.extend((a, b))
            first = a["mode"]
            gaps.append(b["start"] - a["end"])
            if b["mode"] == baseline:
                a, b = b, a
            deltas.append(b["submit_us"] - a["submit_us"])
            by_first[first].append(deltas[-1])
        if not deltas and not allow_empty_sessions:
            raise ValueError(f"No complete counter pairs for {case}")
        comparisons.append(dict(case=case, baseline=baseline, variant=variant,
                                dropped_pairs=len(group) // 2 - len(deltas),
                                median_gap_us=statistics.median(gaps) / 1000 if gaps else None,
                                by_first={mode: dict(pairs=len(values),
                                                    median_delta_us=statistics.median(values))
                                          for mode, values in by_first.items()},
                                delta_us=deltas,
                                median_delta_us=statistics.median(deltas) if deltas else None))
    if allow_empty_sessions:
        signatures = {}
        retained = set()
        for row in comparisons:
            case = row["case"]
            base = re.sub(r"@[1-9][0-9]*$", "", case)
            group = cases[case]
            signature = (row["variant"], group[0]["frames"], group[0]["passes"], group[0]["hash"])
            if signatures.setdefault(base, signature) != signature:
                raise ValueError(f"Different variants, outputs or workloads across sessions for {base}")
            if base != case and row["delta_us"]:
                retained.add(base)
        for row in comparisons:
            if row["delta_us"]:
                continue
            case = row["case"]
            base = re.sub(r"@[1-9][0-9]*$", "", case)
            if base == case or base not in retained:
                raise ValueError(f"No complete counter pairs for {case} or another session of the same case")
            row["drop_reason"] = "Counter stream ended before first complete pair"
    return kept, comparisons


def window_clocks(samples):
    """Average core, top and DDR frequencies over each window using held readings."""
    if not isinstance(samples, list) or not samples:
        raise ValueError("Expected nonempty clock timeline")
    times = []
    previous_end = 0
    for row in samples:
        if (not isinstance(row, (list, tuple)) or len(row) != 5 or
                any(type(x) is not int or x < 0 for x in row) or row[0] > row[4] or
                row[0] < previous_end or (times and row[0] <= times[-1])):
            raise ValueError(f"Invalid clock sample {len(times)}")
        times.append(row[0])
        previous_end = row[4]

    def average(run, *, steady=False):
        start, end = run["start"], run["end"]
        lo = bisect_right(times, start) - 1
        hi = bisect_left(times, end)
        if lo < 0 or hi >= len(times) or hi - lo < 4:
            return None
        totals = [0, 0, 0]
        for i in range(lo, hi):
            row = samples[i]
            if (times[i+1] - row[0] > 5_000_000 or row[4] - row[0] > 800_000
                    or not all(row[1:4])):
                return None
            if steady and any(row[j] != samples[lo][j] for j in (1, 2, 3)):
                return None
            duration = min(end, times[i+1]) - max(start, row[0])
            for j in range(3):
                totals[j] += row[j+1] * duration
        return [v / (end - start) for v in totals]

    return average


def paired_metrics(runs, baseline, graphics, clocks=None):
    """Pool retained pairs across fsrun_pair's case@N sessions."""
    groups = defaultdict(list)
    average = window_clocks(clocks) if clocks is not None else None
    for i in range(0, len(runs), 2):
        a, b = runs[i:i+2]
        first = a["mode"]
        if b["mode"] == baseline:
            a, b = b, a
        case = re.sub(r"@[1-9][0-9]*$", "", a["case"])
        groups[case].append((first, a, b))

    results = []
    for case, pairs in sorted(groups.items()):
        variants = {b["mode"] for _, a, b in pairs}
        workloads = {(a["frames"], a["passes"], a["hash"]) for _, a, b in pairs}
        if len(variants) != 1 or len(workloads) != 1:
            raise ValueError(f"Different variants, outputs or workloads across sessions for {case}")
        quiet = [(first, a, b) for first, a, b in pairs
                 if not (a["totals"]["ITER_FRAG_ACTIVE"] or b["totals"]["ITER_FRAG_ACTIVE"])]
        row = dict(case=case, baseline=baseline, variant=variants.pop(), pairs=len(pairs),
                   metrics=metric_changes(pairs, graphics))
        if average:
            matched = []
            steady = []
            missing = 0
            for first, a, b in pairs:
                x, y = average(a), average(b)
                if x is None or y is None:
                    missing += 1
                elif all(abs(u - v) <= 0.05 * max(u, v) for u, v in zip(x, y)):
                    matched.append((first, a, b))
                    if (x == y and average(a, steady=True) is not None
                            and average(b, steady=True) is not None):
                        steady.append((first, a, b))
            row["clock_matched"] = dict(pairs=len(matched), incomplete=missing,
                                        outside_band=len(pairs) - missing - len(matched),
                                        metrics=metric_changes(matched, graphics))
            row["clock_steady"] = dict(pairs=len(steady), metrics=metric_changes(steady, graphics))
        if not graphics:
            row["no_fragment_pairs"] = len(quiet)
            if 0 < len(quiet) < len(pairs):
                row["no_fragment_metrics"] = metric_changes(quiet)
        results.append(row)
    return results


def metric_changes(pairs, graphics=False):
    metrics = {}
    ratios = {"position_wait_per_warp": ("PRIMASSY_POS_SHADER_WAIT", "POS_SHADER_WARPS"),
              "tiler_cycles_per_triangle": ("TILER_ACTIVE", "TRIANGLES")} if graphics else {
                  "tasks_per_job": ("ITER_COMP_TASK_COMPLETED", "ITER_COMP_JOB_COMPLETED"),
                  "compute_cycles_per_warp": ("ITER_COMP_ACTIVE", "COMPUTE_WARPS"),
              }
    for key in ("submit_us", *COUNTERS, *ratios):
        changes = []
        by_first = defaultdict(list)
        for first, a, b in pairs:
            if key in ratios:
                num, den = ratios[key]
                if not a["totals"][den] or not b["totals"][den]:
                    continue
                x, y = (r["totals"][num] / r["totals"][den] for r in (a, b))
            else:
                x, y = ((r["submit_us"] if key == "submit_us" else r["totals"][key])
                        for r in (a, b))
            if x:
                change = 100 * (y - x) / x
                changes.append(change)
                by_first[first].append(change)
        if changes:
            metrics[key] = dict(pairs=len(changes), lower=sum(d < 0 for d in changes),
                                median_pct=round(statistics.median(changes), 2),
                                by_first={m: round(statistics.median(ds), 2)
                                          for m, ds in by_first.items()})
    return metrics


def summarize(lines, stream, skip=0, paired_baseline=None, *, graphics=False, targets=None,
              window_totals=False, metrics=False, clocks=None, allow_empty_sessions=False):
    if clocks is not None and not metrics:
        raise ValueError("--clocks requires --paired-metrics")
    if metrics and paired_baseline is None:
        raise ValueError("--paired-metrics requires --paired-baseline")
    if allow_empty_sessions and paired_baseline is None:
        raise ValueError("--allow-empty-sessions requires --paired-baseline")
    runs = windows(lines, skip, graphics, targets=targets)
    graphics = graphics or targets is not None
    if window_totals:
        for run in runs:
            run["counters"] = [0] * 512
    index = samples = 0
    previous = None
    while data := stream.read(RECORD.size):
        if len(data) != RECORD.size:
            raise ValueError("Truncated counter record")
        row = RECORD.unpack(data)
        start, end = row[:2]
        if end <= start or (previous is not None and previous != start):
            raise ValueError(f"Discontinuous counter timestamps at sample {samples}")
        if not samples and start > runs[0]["start"]:
            raise ValueError("Sampling started too late")
        previous = end
        samples += 1
        mid = start + end
        while index < len(runs) and mid >= 2 * runs[index]["end"]:
            index += 1
        if index == len(runs) or mid <= 2 * runs[index]["start"]:
            continue
        run = runs[index]
        run["samples"] += 1
        if window_totals:
            run["counters"] = list(map(add, run["counters"], row[2:]))
        else:
            for name, offset in COUNTERS.items():
                run["totals"][name] += row[offset]
    if previous is None or (paired_baseline is None and previous < runs[-1]["end"]):
        raise ValueError("Sampling ended too early")

    summary = dict(samples=samples)
    if paired_baseline is not None:
        runs, summary["pairs"] = paired_runs(runs, paired_baseline, previous,
                                           allow_empty_sessions=allow_empty_sessions)
        if allow_empty_sessions:
            summary["dropped_sessions"] = [
                dict(case=row["case"], dropped_pairs=row["dropped_pairs"], reason=row["drop_reason"])
                for row in summary["pairs"] if "drop_reason" in row]
    groups = defaultdict(list)
    for run in runs:
        if not run["samples"]:
            raise ValueError(f"No samples in window starting at {run['start']}")
        if window_totals:
            # Keep the four hardware blocks in XML order, without timestamps.
            run["totals"] = {name: run["counters"][offset - 2]
                             for name, offset in COUNTERS.items()}
        groups[run["case"], run["mode"]].append(run)
    results = []
    for (case, mode), group in sorted(groups.items()):
        counts = {key: round(statistics.median(r["totals"][key] / r["dispatches"]
                                               for r in group), 2) for key in COUNTERS}
        row = dict(case=case, mode=mode, hash=group[0]["hash"], runs=len(group),
                   submit_us=statistics.median(r["submit_us"] for r in group))
        row["per_pass" if graphics else "per_dispatch"] = counts
        results.append(row)
    summary["medians"] = results
    if metrics:
        summary["paired_metrics"] = paired_metrics(runs, paired_baseline, graphics, clocks)
    if window_totals:
        summary["windows"] = sorted(runs, key=lambda r: r["start"])
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="prefix FSRUN_WINDOW lines with '[case] mode '")
    parser.add_argument("counters", type=Path)
    parser.add_argument("--graphics", action="store_true",
                        help="report counters per render pass, expecting one target unless --targets is set")
    parser.add_argument("--targets", type=lambda x: x if x == "mixed" else int(x),
                        choices=(*range(1, 9), "mixed"),
                        help="expect this many colour targets, or mixed for a fixed count per case")
    parser.add_argument("--skip", type=int, default=0, help="discard leading warmup runs")
    parser.add_argument("--paired-baseline", metavar="MODE",
                        help="pair successive runs per case, dropping pairs past counter end")
    parser.add_argument("--allow-empty-sessions", action="store_true",
                        help="report and discard case@N sessions with no complete counter pairs, "
                             "requiring a matching retained session of the same case and --paired-baseline")
    parser.add_argument("--paired-metrics", action="store_true",
                        help="pool case@N sessions and report median paired percent changes "
                             "and counts of lower values, excluding zero baselines per metric")
    parser.add_argument("--window-totals", action="store_true",
                        help="include 512 raw counter totals for each retained window in compact JSON")
    parser.add_argument("--clocks", type=Path,
                        help="also summarize pairs within 5%% and the subset with identical, "
                             "steady readings on all three clock domains "
                             "using JSON rows [start_ns, core, top, ddr, end_ns]")
    args = parser.parse_args()
    if args.skip < 0:
        parser.error("--skip must be nonnegative")
    try:
        with args.log.open(encoding="utf-8") as log, args.counters.open("rb") as stream:
            clocks = json.loads(args.clocks.read_text()) if args.clocks is not None else None
            if args.clocks is not None and clocks is None:
                raise ValueError("Expected clock timeline, got null")
            summary = summarize(log, stream, args.skip, args.paired_baseline,
                                graphics=args.graphics, targets=args.targets, window_totals=args.window_totals,
                                metrics=args.paired_metrics, clocks=clocks,
                                allow_empty_sessions=args.allow_empty_sessions)
            print(json.dumps(summary, indent=None if args.window_totals else 2))
    except (ValueError, KeyError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
