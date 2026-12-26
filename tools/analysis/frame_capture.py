"""Group a PANVK_G2_TRACE_WINDOW trace by host present intervals and match GPU records by ID.
Use 'read LOG' offline, 'take OUT --serial ... --pid ... --live ... --trace ...'
for a short capture, or 'report OUT --serial ...' to analyze it again on the tablet.
The log contains commands and timings, not Vulkan object contents or replayable API calls.
"""
import argparse
import base64
import bisect
import collections
import gzip
import hashlib
import json
from pathlib import Path
import re
import shlex
import statistics
import struct
import subprocess
import time
import zipfile


def duration(intervals, freq):
    """Union of timestamp intervals. Overlapping jobs count just once."""
    if not intervals or not freq:
        return None
    busy = end = 0
    for a, b in sorted(intervals):
        busy += max(0, b - max(end, a))
        end = max(b, end)
    return round(busy * 1000 / freq, 4)


def solo_ticks(gpu, fragment_sets=None):
    """Accumulate isolated compute dispatches and exact fragment-only sets.

    Sweep the entire trace, including jobs outside complete host intervals.
    A timestamp span may include stalls. This is not predicted time saved.
    """
    edges = []
    for kind, records in gpu.items():
        for idx, ts in records.items():
            for offset in range(0, len(ts), 2):
                a, b = ts[offset:offset + 2]
                if 0 < a < b:
                    key = (kind, idx, offset)
                    edges.append((a, True, key))
                    edges.append((b, False, key))
    active = set()
    ticks = collections.Counter()
    previous = 0
    for stamp, start, key in sorted(edges):
        if active and stamp > previous:
            kind, idx, _ = next(iter(active))
            if len(active) == 1 and kind == "pprofcs":
                ticks[idx] += stamp - previous
            elif fragment_sets is not None and all(
                    k == "pprof" and offset == 0 for k, _, offset in active):
                fragment_sets[frozenset(i for _, i, _ in active)] += stamp - previous
        if start:
            active.add(key)
        else:
            active.remove(key)
        previous = stamp
    return ticks


def exclusive_fragments(sets, fragments, freq, intervals):
    """Group by draw signature only after excluding cross-frame overlap."""
    ticks = collections.Counter()
    seen = collections.defaultdict(set)
    for ids, elapsed in sets.items():
        if any(i not in fragments for i in ids):
            continue
        seq = fragments[next(iter(ids))][0]
        if any(fragments[i][0] != seq for i in ids):
            continue
        jobs = tuple(sorted(fragments[i][1] for i in ids))
        ticks[jobs] += elapsed
        seen[jobs].add(seq)
    return [dict(jobs=[dict(position=p, draws=n, shaders=h) for p, n, h in jobs],
                 intervals=len(seen[jobs]), mean_ms=round(t * 1000 / (freq * intervals), 4))
            for jobs, t in ticks.most_common(8)]


def fragment_passes(gpu, layouts, fragments, frames, sets, freq, isolated):
    """Combine identical pass signatures across positions, keeping query modes apart."""
    groups = collections.defaultdict(list)
    for idx, (seq, (_, count, shaders)) in fragments.items():
        start, end = gpu["pprof"][idx][:2]
        if idx not in layouts or shaders is None or not 0 < start <= end:
            continue
        draws = frames[seq]["fragment_draws"][idx % 32768]
        queries = sum(bool(d.get("sample_id")) for d in draws)
        tagged = sum("sample_id" in d for d in draws)
        mode = ("untagged" if not tagged else "all" if queries == count else
                "none" if not queries and tagged == count else "mixed")
        groups[layouts[idx], shaders, mode].append((idx, seq, count))

    rows = []
    for (layout, shaders, mode), jobs in groups.items():
        ticks = sum(sets.get(frozenset([i]), 0) for i, _, _ in jobs)
        if not ticks:
            continue
        hits = len({seq for _, seq, _ in jobs})
        row = dict(layout=layout, shaders=shaders, queries=mode,
                   jobs=len(jobs), intervals=hits, draws=sum(n for _, _, n in jobs),
                   mean_ms=round(ticks * 1000 / (freq * len(frames)), 4),
                   ms_per_job=round(ticks * 1000 / (freq * len(jobs)), 4))
        totals = collections.Counter()
        for idx, _, _ in jobs:
            totals.update(isolated.get(idx, {}))
        if totals["samples"] >= 8:
            row["isolated"] = dict(samples=totals["samples"], ms=round(totals["ns"] / 1e6, 3),
                                   raster_quads=totals["FRAG_QUADS_RAST"],
                                   early_kills=totals["FRAG_QUADS_EZS_KILL"],
                                   late_tests=totals["FRAG_LZS_TEST"], late_kills=totals["FRAG_LZS_KILL"])
        rows.append((ticks, row))
    return [row for _, row in sorted(rows, key=lambda pair: -pair[0])[:12]]


def counter_profile(gpu, shaders, freq, counters, fragments=None, isolated=None):
    """Attribute only complete, isolated samples on a shared nanosecond clock."""
    if freq != 1_000_000_000 or not counters or len(counters) % (514 * 8):
        return {"skipped": "unknown clock or counter layout"}
    stages = ("ITER_COMP_ACTIVE", "ITER_FRAG_ACTIVE", "TILER_ACTIVE")
    starts = {k: [] for k in stages}
    ends = {k: [] for k in stages}
    jobs = []
    for kind, records in gpu.items():
        for idx, times in records.items():
            for stage, a, b in zip(stages[:1] if kind == "pprofcs" else stages[1:],
                                   times[::2], times[1::2]):
                if 0 < a < b:
                    starts[stage].append(a)
                    ends[stage].append(b)
                    jobs.append((a, b, stage, idx))
    for k in stages:
        starts[k].sort()
        ends[k].sort()
    jobs.sort(key=lambda job: job[0])
    predicted = {k: [] for k in stages}
    measured = {k: [] for k in stages}
    samples = collections.defaultdict(collections.Counter)
    groups = collections.defaultdict(collections.Counter)
    active = []
    j = previous = 0
    guard = 25_000
    for row in struct.iter_unpack("<514Q", counters):
        a, b = row[:2]
        if a < previous or b < a:
            return {"skipped": "nonmonotonic counters"}
        previous = b
        if b == a:
            continue
        mid = (a + b) // 2
        for k in stages:
            predicted[k].append(bisect.bisect_right(starts[k], mid) >
                                bisect.bisect_right(ends[k], mid))
            measured[k].append(row[COUNTERS[k]] / (b - a))
        while j < len(jobs) and jobs[j][0] < b + guard:
            active.append(jobs[j])
            j += 1
        active = [job for job in active if job[1] > a - guard]
        if not active or not all(x <= a - guard and y >= b + guard for x, y, _, _ in active):
            continue
        if len(active) == 1 and active[0][2] == stages[0]:
            x = samples[shaders[active[0][3]]]
        elif fragments and all(stage == stages[1] and idx in fragments
                               for _, _, stage, idx in active):
            keys = [fragments[idx] for _, _, _, idx in active]
            if len({seq for seq, _ in keys}) != 1:
                continue
            x = groups[tuple(sorted(key for _, key in keys))]
            for name, index in FRAGMENT_COUNTERS.items():
                x[name] += row[index]
            if (isolated is not None and len(active) == 1 and row[COUNTERS["ITER_FRAG_ACTIVE"]]
                    and not row[COUNTERS["ITER_COMP_ACTIVE"]] and not row[COUNTERS["TILER_ACTIVE"]]):
                sample = isolated.setdefault(active[0][3], collections.Counter())
                sample.update(samples=1, ns=b - a)
                for name, index in FRAGMENT_COUNTERS.items():
                    sample[name] += row[index]
        else:
            continue
        x.update(samples=1, ns=b - a, core=row[COUNTERS["EXEC_CORE_ACTIVE"]],
                 lsc=row[COUNTERS["EXEC_MSG_STALLED_LSC"]], tex=row[COUNTERS["EXEC_MSG_STALLED_TEX"]],
                 beats=row[COUNTERS["L2_EXT_READ_BEATS"]] + row[COUNTERS["L2_EXT_WRITE_BEATS"]])
    correlations = {}
    for k in stages:
        try:
            correlations[k] = round(statistics.correlation(predicted[k], measured[k]), 3)
        except statistics.StatisticsError:
            continue
    report = dict(activity_correlation=correlations)
    if (correlations.get(stages[0], 0) < 0.7 or
            max((correlations.get(k, 0) for k in stages[1:])) < 0.7):
        return dict(report, skipped="inconclusive clock alignment")
    report["solo_compute"] = {
        k: dict(samples=v["samples"], ms=round(v["ns"] / 1e6, 3),
                lsc_per_kcycle=round(1000 * v["lsc"] / v["core"], 1),
                tex_per_kcycle=round(1000 * v["tex"] / v["core"], 1),
                ext_GBps=round(32 * v["beats"] / v["ns"], 2))
        for k, v in sorted(samples.items(), key=lambda pair: -pair[1]["ns"])[:8]
        if v["samples"] >= 8 and v["core"]
    }
    if groups and correlations.get(stages[1], 0) >= 0.7:
        def ratio(count, total):
            return round(100 * count / total, 1) if total else None

        report["fragment_groups"] = [
            dict(jobs=[dict(position=p, draws=n, shaders=hashes) for p, n, hashes in keys],
                 samples=v["samples"], ms=round(v["ns"] / 1e6, 3),
                 lsc_per_kcycle=round(1000 * v["lsc"] / v["core"], 1),
                 vary_per_kcycle=round(1000 * v["EXEC_MSG_STALLED_VARY"] / v["core"], 1),
                 raster_quads=v["FRAG_QUADS_RAST"],
                 partial_quads_pct=ratio(v["FRAG_PARTIAL_QUADS_RAST"], v["FRAG_QUADS_RAST"]),
                 early_kill_per_raster_pct=ratio(v["FRAG_QUADS_EZS_KILL"], v["FRAG_QUADS_RAST"]),
                 late_kill_per_test_pct=ratio(v["FRAG_LZS_KILL"], v["FRAG_LZS_TEST"]),
                 tex_per_kcycle=round(1000 * v["tex"] / v["core"], 1))
            for keys, v in sorted(groups.items(), key=lambda pair: -pair[1]["ns"])[:8]
            if v["samples"] >= 8 and v["core"]
        ]
    return report


def analyze(text, pid=None, *, counters=None, profile=None):
    gpu = {"pprof": {}, "pprofcs": {}}
    coverage = {}
    sample_ids = set()
    shaders = {}
    shapes = {}
    fragments = {}
    layouts = {}
    frames = []
    current = None
    processes = set()
    frequencies = set()
    for line in text.splitlines():
        if line.startswith(" coverage "):
            m = re.fullmatch(r" coverage (\d+) (\d+)", line)
            if not m or not 1 <= int(m[1]) <= 65536:
                raise ValueError("Malformed coverage record")
            idx = int(m[1])
            if idx in coverage:
                raise ValueError(f"Repeated coverage ID {idx}")
            coverage[idx] = int(m[2])
            continue
        if line.startswith((" pprof ", " pprofcs ")):
            words = line.split()
            kind = words[0]
            n = 4 if kind == "pprof" else 2
            if len(words) < 7 + n or not words[1].isdigit() or not all(x.isdigit() for x in words[-n:]):
                continue
            idx = int(words[1])
            if idx in gpu[kind]:
                raise ValueError(f"Repeated {kind} ID {idx}, split the log by process and capture")
            gpu[kind][idx] = list(map(int, words[-n:]))
            if kind == "pprof" and profile is not None and len(words) == 16:
                layout = " ".join(words[2:9])
                if re.fullmatch(r"\d+x\d+ t\d+ rt\d+ z\d+ ld[0-9a-f]+ st[0-9a-f]+ f\d+", layout):
                    layouts[idx] = layout
            if kind == "pprofcs":
                shaders[idx] = words[2]
                local = re.fullmatch(r"(\d+)x(\d+)x(\d+)", words[4])
                grid = re.fullmatch(r"(\d+)x(\d+)x(\d+)", words[5])
                # Driver flags are shader/precompiled, then direct/indirect.
                # Grid dimensions are read back from the dispatch registers.
                if local and grid and words[6] in ("sd", "si", "pd", "pi"):
                    shapes[idx] = (local.groups(), grid.groups(), words[6])
            continue
        m = re.match(r"PANVK_G2_V1 pid=(\d+) tid=\d+ t=([0-9.]+) (.*)", line)
        if not m:
            continue
        process, stamp, message = m.groups()
        if message.startswith("draw ") and " sample=" in message:
            m = re.search(r" sample=(\d+)$", message)
            if not m or int(m[1]) > 65536:
                raise ValueError("Malformed draw sample ID")
            if idx := int(m[1]):
                processes.add(int(process))
                if idx in sample_ids:
                    raise ValueError(f"Repeated draw sample ID {idx}")
                sample_ids.add(idx)
        if match := re.match(r"pprof(?:cs)? begin freq=(\d+)", message):
            frequencies.add(int(match[1]))
            processes.add(int(process))
        if message.startswith("frame_boundary "):
            processes.add(int(process))
            if pid is not None and int(process) != pid:
                continue
            seq = int(message.split()[1])
            if current and seq == current["seq"] + 1:
                current["end"] = float(stamp)
                frames.append(current)
            current = dict(seq=seq, start=float(stamp), events=[])
        elif current and (pid is None or int(process) == pid):
            current["events"].append(message)
    if not frames:
        raise ValueError("No consecutive presents. Raw data retained. Check process, capture range and log limit.")
    if len(processes) != 1 or (pid is not None and pid not in processes):
        raise ValueError(f"Expected one producer for untagged GPU records, found {processes}")
    if len(frequencies) > 1 or 0 in frequencies:
        raise ValueError(f"Inconsistent timestamp frequencies {frequencies}")
    freq = next(iter(frequencies), None)
    fragment_sets = collections.Counter() if profile is not None else None
    solo = solo_ticks(gpu, fragment_sets) if freq else {}
    output = []
    slots = {i % 32768: i for i in gpu["pprof"]}
    if len(slots) != len(gpu["pprof"]):
        raise ValueError("Ambiguous render slots, use a shorter capture")
    for f in frames:
        events = f.pop("events")
        def values(pattern):
            return [int(m[1]) for e in events if (m := re.match(pattern, e))]
        cs = values(r"dispatch_id (\d+)")
        app = values(r"dispatch_id (\d+) precomp=0")
        deps = values(r"cdep (\d+) ")
        jobs = values(r"pprofjob slot=(\d+)")
        draws = values(r"pprofjob .* draws=(\d+)")
        by_slot = collections.defaultdict(list)
        tagged = False
        for e in events:
            if not e.startswith("draw ") or " fs=" not in e:
                continue
            tagged = True
            if m := re.fullmatch(r"draw slot=(\d+) vs=([0-9a-f]{8}) .* fs=([0-9a-f]{8}) "
                                 r"fbytes=(\d+) fregs=(\d+) ftls=(\d+) finstrs=(\d+) ftex=(\d+)"
                                 r"(?: sample=(\d+))?", e):
                slot, vs, fs, *stats, sample = m.groups()
                size, regs, tls, ins, tex = map(int, stats)
                draw = dict(vs=vs, fs=fs if size else None, bytes=size, registers=regs,
                            tls=tls, instructions=ins, texture=tex)
                if sample is not None:
                    draw.update(sample_id=int(sample), passed_samples=coverage.get(int(sample)))
                by_slot[int(slot)].append(draw)
        for position, (slot, count) in enumerate(zip(jobs, draws), 1):
            idx = slots.get(slot)
            if idx is None:
                continue
            if idx in fragments:
                raise ValueError("Repeated render slot in present intervals")
            records = by_slot.get(slot, [])
            if tagged and len(records) != count:
                continue
            # A completed tiler alone doesn't establish that the fragment
            # counter has been written. Keep the ID, but discard the value.
            start, end = gpu["pprof"][idx][:2]
            if not 0 < start <= end:
                for draw in records:
                    if "sample_id" in draw:
                        draw["passed_samples"] = None
            hashes = tuple(sorted({row["fs"] for row in records if row["fs"]})) if records else None
            fragments[idx] = (len(output), (position, count, hashes))
            if records:
                f.setdefault("fragment_draws", {})[slot] = records
        kinds = collections.Counter(e.split()[0] for e in events if e)
        intervals = collections.defaultdict(list)
        by_shader = collections.defaultdict(list)
        by_shape = collections.defaultdict(collections.Counter)
        missing_compute = 0
        missing = 0
        for kind, ids in (("pprofcs", cs), ("pprof", [slots.get(i) for i in jobs])):
            for idx in ids:
                ts = gpu[kind].get(idx, [])
                stages = ("compute",) if kind == "pprofcs" else ("fragment", "tiling")
                found = False
                for stage, a, b in zip(stages, ts[::2], ts[1::2]):
                    if 0 < a <= b:
                        found = True
                        intervals[stage].append((a, b))
                        if stage == "compute":
                            by_shader[shaders[idx]].append((a, b))
                            if idx in shapes:
                                by_shape[shaders[idx]][shapes[idx]] += 1
                missing += not found
                missing_compute += kind == "pprofcs" and not found
        combined = [pair for group in intervals.values() for pair in group]
        shader_ms = {key: duration(group, freq) for key, group in by_shader.items()}
        alone = collections.Counter()
        if freq:
            for idx in cs:
                if idx in shaders:
                    alone[shaders[idx]] += solo.get(idx, 0)
        solo_ms = {key: round(ticks * 1000 / freq, 4) for key, ticks in alone.items()}
        output.append(dict(**f, present_ms=round((f["end"]-f["start"])*1000, 3),
                           dispatches=len(cs), precompiled=len(cs)-len(app), dispatch_ids=cs, job_slots=jobs,
                           jobs=len(jobs), draws=kinds["draw"], expected_draws=sum(draws),
                           barriers=kinds["barrier"], fills=sum(e.startswith("cdep fill ") for e in events),
                           unmatched_deps=sum((collections.Counter(app)-collections.Counter(deps)).values()),
                           missing_gpu=missing, busy_ms=duration(combined, freq),
                           compute_ms=duration(intervals["compute"], freq),
                           fragment_ms=duration(intervals["fragment"], freq),
                           tiling_ms=duration(intervals["tiling"], freq),
                           compute_by_hash_ms=shader_ms, solo_by_hash_ms=solo_ms))
        output[-1]["missing_compute_gpu"] = missing_compute
        if kinds["wls_wait"]:
            sizes = values(r"wls_wait bytes=(\d+)$")
            if len(sizes) != kinds["wls_wait"]:
                raise ValueError("Malformed WLS wait record")
            output[-1]["wls_wait_bytes"] = sizes
        output[-1]["compute_shapes_by_hash"] = {
            key: [dict(local=list(map(int, local)), grid=list(map(int, grid)),
                       indirect=flags[1] == "i", precompiled=flags[0] == "p", dispatches=count)
                  for (local, grid, flags), count in counts.items()]
            for key, counts in by_shape.items()
        }
    if profile is not None:
        if any(f["missing_gpu"] for f in output):
            profile["skipped"] = "missing GPU records"
        else:
            if fragment_sets:
                groups = exclusive_fragments(fragment_sets, fragments, freq, len(output))
                if groups:
                    profile["exclusive_fragment_groups"] = groups
            isolated = {}
            if counters is not None:
                profile.update(counter_profile(gpu, shaders, freq, counters, fragments, isolated))
                if "skipped" in profile or profile.get("activity_correlation", {}).get("ITER_FRAG_ACTIVE", 0) < 0.7:
                    isolated.clear()
            if layouts and fragment_sets:
                passes = fragment_passes(gpu, layouts, fragments, output, fragment_sets, freq, isolated)
                if passes:
                    profile["fragment_passes"] = passes
    return output


def run(serial, command, uid=None, timeout=30):
    if uid is not None:
        # Project tablet has adbd running as root. Drop privileges for each command.
        command = as_user(uid, command)
    return subprocess.check_output(["adb", "-s", serial, "exec-out", command], timeout=timeout)


# counter_timeline.c stores two timestamps, then four blocks of 128 u64s.
# Offsets from tools/references/libGPUCounters-2.5.0/Mali G2.xml.
COUNTERS = dict(GPU_ACTIVE=6, ITER_COMP_ACTIVE=34, ITER_FRAG_ACTIVE=50,
                TILER_ACTIVE=134, L2_EXT_READ_BEATS=290, L2_EXT_WRITE_BEATS=305,
                EXEC_CORE_ACTIVE=412, FRAG_SHADER_THREADS=455,
                EXEC_MSG_STALLED_TEX=498, EXEC_MSG_STALLED_LSC=502)
FRAGMENT_COUNTERS = dict(FRAG_PARTIAL_QUADS_RAST=396, FRAG_QUADS_RAST=397,
                         FRAG_QUADS_EZS_KILL=400, FRAG_LZS_TEST=401, FRAG_LZS_KILL=402,
                         EXEC_MSG_STALLED_VARY=499)


def fragment_coverage(frames):
    """Rank passing samples, affected by depth tests and MSAA, not shader time."""
    totals = collections.Counter()
    excluded = collections.Counter()
    stats = {}
    counts = collections.Counter()
    intervals = 0
    for f in frames:
        by_slot = f.get("fragment_draws", {})
        if f["draws"] != f["expected_draws"] or sum(map(len, by_slot.values())) != f["draws"]:
            continue
        intervals += 1
        # Absent groups count as zero. If even one draw of a group lacks a
        # measurement, exclude its entire interval, including partial sums.
        partial = collections.Counter()
        missing = set()
        for position, slot in enumerate(f["job_slots"], 1):
            for draw in by_slot.get(slot, by_slot.get(str(slot), [])):
                key = position, draw["fs"]
                if draw.get("passed_samples") is None:
                    if "sample_id" not in draw:
                        counts["untagged"] += 1
                    elif not draw["sample_id"]:
                        counts["unavailable"] += 1
                    else:
                        counts["missing"] += 1
                    missing.add(key)
                    continue
                counts["measured"] += 1
                if draw["fs"] is not None:
                    stats[key] = draw["instructions"], draw["texture"]
                    partial[key] += draw["passed_samples"]
        for key in missing:
            del partial[key]
        excluded.update(missing)
        totals.update(partial)
    if not (counts["measured"] or counts["missing"] or counts["unavailable"]):
        return None
    rows = []
    for key, samples in totals.items():
        n = intervals - excluded[key]
        instructions, texture = stats[key]
        rows.append(dict(position=key[0], fs=key[1], measured_intervals=n,
                         mean_passed_samples=round(samples / n, 2),
                         instructions=instructions, texture=texture))
    rows.sort(key=lambda r: -r["mean_passed_samples"])
    return dict(intervals=intervals, excluded_intervals=len(frames) - intervals,
                measured_draws=counts["measured"], missing_draws=counts["missing"],
                unavailable_draws=counts["unavailable"], untagged_draws=counts["untagged"],
                top=rows[:16])


def summarize(frames, counters):
    if not counters or len(counters) % (514 * 8):
        raise ValueError("Invalid counter stream")
    totals = collections.Counter()
    by_activity = collections.defaultdict(collections.Counter)
    stages = {"compute": 34, "fragment": 50, "tiler": 134}
    samples = 0
    for row in struct.iter_unpack("<514Q", counters):
        if row[1] < row[0]:
            raise ValueError("Invalid counter timestamps")
        if not samples:
            start = row[0]
        samples += 1
        for name, idx in COUNTERS.items():
            totals[name] += row[idx]
        # A single sample can cover overlapping jobs or a stage transition.
        # Keep it in one bucket without assigning the stalls to any one job.
        activity = "+".join(k for k, i in stages.items() if row[i]) or "none"
        by_activity[activity].update(samples=1, tex=row[COUNTERS["EXEC_MSG_STALLED_TEX"]],
                                    lsc=row[COUNTERS["EXEC_MSG_STALLED_LSC"]])
    fields = ("dispatches", "jobs", "draws", "barriers", "fills",
              "present_ms", "busy_ms", "compute_ms", "fragment_ms", "tiling_ms")
    medians = {}
    for field in fields:
        vals = [f[field] for f in frames if f[field] is not None]
        if vals:
            medians[field] = round(statistics.median(vals), 4)
    shaders = collections.Counter()
    solo = collections.Counter()
    for f in frames:
        shaders.update({k: v for k, v in f["compute_by_hash_ms"].items() if v is not None})
        solo.update(f["solo_by_hash_ms"])
    details = {}
    for key, _ in shaders.most_common(8):
        shape_counts = collections.Counter()
        times = []
        for f in frames:
            for shape in f.get("compute_shapes_by_hash", {}).get(key, []):
                shape_counts[(tuple(shape["local"]), tuple(shape["grid"]),
                              shape["indirect"], shape["precompiled"])] += shape["dispatches"]
            # A missing compute record could belong to any shader. Exclude that
            # whole interval from tail statistics, and count absent shaders as zero.
            if not f.get("missing_compute_gpu", f["missing_gpu"]):
                times.append(f["compute_by_hash_ms"].get(key, 0))
        times.sort()
        details[key] = dict(
            timed_intervals=len(times), excluded_intervals=len(frames)-len(times),
            matched_dispatches=sum(shape_counts.values()), shape_variants=len(shape_counts),
            median_ms=round(statistics.median(times), 4) if times else None,
            p95_ms=times[max(0, (95 * len(times) + 99) // 100 - 1)] if times else None,
            max_ms=times[-1] if times else None,
            shapes=[dict(local=local, grid=grid, indirect=indirect, precompiled=precompiled,
                         dispatches=count)
                    for (local, grid, indirect, precompiled), count in shape_counts.most_common(3)])
    wls = [f["wls_wait_bytes"] for f in frames if f.get("wls_wait_bytes")]
    extra = {}
    if coverage := fragment_coverage(frames):
        extra["fragment_coverage"] = coverage
    if wls:
        extra["wls_waits"] = dict(intervals=len(wls), count=sum(map(len, wls)),
                                  max_per_interval=max(map(len, wls)),
                                  max_active_bytes=max(map(max, wls)))
    return dict(**extra, intervals=len(frames), first=frames[0]["seq"], last=frames[-1]["seq"],
                missing_gpu=sum(f["missing_gpu"] for f in frames),
                missing_deps=sum(f["unmatched_deps"] for f in frames),
                draw_mismatches=sum(f["draws"] != f["expected_draws"] for f in frames),
                median=medians, top_compute_mean_ms={k: round(v/len(frames), 4)
                                                     for k, v in shaders.most_common(8)},
                top_solo_mean_ms={k: round(v/len(frames), 4)
                                  for k, v in solo.most_common(8) if v > 0},
                top_compute_details=details,
                samples=samples, counter_ms=round((row[1]-start)/1e6, 3), counter_totals=totals,
                stalls_by_sample_activity=dict(by_activity))


def device(info, archive=False):
    # Run after recording. Reuse the exact byte range even if the log grew.
    start, end = info["start"], info["end"]
    if not 0 <= start <= end:
        raise ValueError("Invalid trace range")
    with open(info["trace"], "rb") as log:
        log.seek(start)
        events = log.read(end - start)
    counters = Path(info["counter_file"]).read_bytes()
    if len(events) != end - start or len(counters) != info["counter_bytes"]:
        raise ValueError("Truncated trace or counters")
    results = dict(input_bytes=len(events)+len(counters), counter_status=info["counter_status"])
    frames = []
    try:
        results["profile"] = {}
        frames = analyze(events.decode(errors="replace"), info["pid"],
                         counters=counters, profile=results["profile"])
        results.update(summarize(frames, counters))
    except ValueError as err:
        results["error"] = str(err)
    if archive:
        name = info["counter_file"] + ".zip"
        with zipfile.ZipFile(name, "w", zipfile.ZIP_DEFLATED, compresslevel=1) as z:
            z.writestr("meta.json", json.dumps(info))
            z.writestr("frames.json", json.dumps(frames))
            z.writestr("summary.json", json.dumps(results))
            z.writestr("events.log", events)
            z.writestr("counters.bin", counters)
        results["archive_bytes"] = Path(name).stat().st_size
        results["archive_sha256"] = hashlib.sha256(Path(name).read_bytes()).hexdigest()
    return results


def as_user(uid, command):
    if uid <= 0:
        raise ValueError("Expected an unprivileged UID")
    return f"su {uid} -c " + shlex.quote(command)


def tablet(a):
    """No raw data leaves the tablet through ADB. Use the bundled glibc Python."""
    info = json.loads((a.out / "meta.json").read_text())
    uid = int(info["uid"])
    digest = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    script = shlex.quote(a.script)
    # The shell can read the sync directory, the app can read its own data.
    reader = as_user(2000, f"cat {script}")
    meta = base64.b64encode(json.dumps(info).encode()).decode()
    # Check the exact bytes before running the synced script in the app.
    bootstrap = ("import hashlib,sys; data=sys.stdin.buffer.read(); "
                 f"hashlib.sha256(data).hexdigest() == '{digest}' or "
                 "sys.exit('Sync the current frame_capture.py first'); "
                 "exec(compile(data,'frame_capture.py','exec'))")
    command = (f"umask 077; cd {shlex.quote(a.linuxfs)} && PYTHONHOME=$PWD/usr "
               "./usr/lib/ld-linux-aarch64.so.1 --library-path ./usr/lib/aarch64-linux-gnu "
               f"./usr/bin/python3 -B -s -P -c {shlex.quote(bootstrap)} device {meta}")
    if a.archive:
        command += " --archive"
    raw = run(a.serial, reader + " | " + as_user(uid, command), timeout=90)
    try:
        report = json.loads(raw)
    except ValueError:
        raise SystemExit(raw.decode(errors="replace")[:600] or "Tablet did not return a summary")
    if a.archive:
        name = Path(info["counter_file"]).name + ".zip"
        source = as_user(uid, "cat " + shlex.quote(info["counter_file"] + ".zip"))
        dest = shlex.quote(a.sync.rstrip("/") + "/" + name)
        # Verify on device before exposing a complete archive to Resilio.
        check = report["archive_sha256"]
        if not re.fullmatch(r"[0-9a-f]{64}", check):
            raise ValueError("Invalid archive checksum")
        sink = as_user(2000, f"set -e; t=$(mktemp /data/local/tmp/capture.XXXXXX); "
                       f"trap 'rm -f \"$t\"' EXIT; cat > \"$t\"; "
                       f"test \"$(sha256sum \"$t\" | cut -d' ' -f1)\" = {check}; "
                       f"cp \"$t\" {dest}; sha256sum {dest}")
        if not run(a.serial, source + " | " + sink, timeout=90).startswith(check.encode()):
            raise ValueError("Archive transfer to the sync directory failed")
        report["sync_file"] = name
    (a.out / "summary.json").write_text(json.dumps(report, indent=2))
    print(json.dumps(report, indent=2))
    if "error" in report:
        raise SystemExit(report["error"])


def take(a):
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    def app(command):
        return run(a.serial, command, uid)
    live, trace = map(shlex.quote, (a.live, a.trace))
    uid = int(run(a.serial, f"stat -c %u /proc/{a.pid}"))
    if uid == 0 or a.pid <= 1:
        raise ValueError("Expected an unprivileged application process")
    def select(pid):
        data = base64.b64encode(struct.pack("<i", pid)).decode()
        return f"echo {data} | base64 -d | dd of={live} bs=4 seek=5 conv=notrunc 2>/dev/null"
    before = app(f"cat {live}")
    if len(before) != 256 or struct.unpack_from("<i", before, 20)[0] not in (-1, 0):
        raise ValueError("Missing live map or another capture in progress")
    start = int(app(f"stat -c %s {trace}"))
    if start >= 56 * 1024**2:
        raise ValueError("Use a fresh trace file for the next session")
    info = dict(pid=a.pid, uid=uid, settings=struct.unpack("<64i", before), label=a.label,
                timestamp=time.time(), window_ms=a.ms)
    counter = shlex.quote(a.counter)
    info.update(start=start, trace=a.trace, period_us=a.period,
                counter_file=f"{a.live}.{time.time_ns()}.bin")
    tmp = shlex.quote(info["counter_file"])
    restore = select(info["settings"][5])
    try:
        result = app(f"umask 077; set -e; trap {shlex.quote(restore)} EXIT; {select(a.pid)}; "
                     f"{counter} {a.period} {a.ms} > {tmp}; {select(0)}; sleep 0.45; "
                     f"{select(-a.pid)}; sleep 0.65")
    finally:
        if app(f"dd if={live} bs=4 skip=5 count=1 2>/dev/null") != before[20:24]:
            app(restore)
    end, size = map(int, app(f"stat -c %s {trace} {tmp}").split())
    info.update(end=end, counter_bytes=size, counter_status=result.decode(errors="replace").strip())
    (out / "meta.json").write_text(json.dumps(info, indent=2))
    print(info["counter_status"])
    if a.screenshot:
        dest = shlex.quote(a.sync.rstrip("/") + "/" + Path(info["counter_file"]).name + ".png")
        run(a.serial, f"screencap -p > {dest}", 2000, 45)


def read_bytes(path):
    data = path.read_bytes()
    return gzip.decompress(data) if data.startswith(b"\x1f\x8b") else data


def main():
    p = argparse.ArgumentParser(description=__doc__)
    commands = p.add_subparsers(dest="cmd", required=True)
    read = commands.add_parser("read")
    read.add_argument("log", type=Path)
    read.add_argument("--counters", type=Path, help="Summarize a paired counter_timeline capture")
    local = commands.add_parser("device", help="Internal tablet-side entry point")
    local.add_argument("metadata")
    local.add_argument("--archive", action="store_true")
    retry = commands.add_parser("report", help="Re-analyze existing data on the tablet")
    take_cmd = commands.add_parser("take")
    for sub in (retry, take_cmd):
        sub.add_argument("out", type=Path)
        sub.add_argument("--serial", required=True)
        sub.add_argument("--linuxfs", default="/data/data/com.droiddeck.launcher/files/linuxfs")
        sub.add_argument("--script", default="/sdcard/mali-g2-sync/drv/frame_capture.py")
        sub.add_argument("--sync", default="/sdcard/mali-g2-sync/shots")
        sub.add_argument("--archive", action="store_true", help="Export the raw capture via Resilio")
    for key in ("live", "trace"):
        take_cmd.add_argument("--" + key, required=True)
    take_cmd.add_argument("--pid", type=int, required=True)
    take_cmd.add_argument("--ms", type=int, default=350, choices=range(100, 1001), metavar="100..1000")
    take_cmd.add_argument("--period", type=int, default=250, help="Counter sampling period in microseconds")
    take_cmd.add_argument("--label", default="")
    take_cmd.add_argument("--counter", default="/data/local/tmp/mali-g2/bin/counter_timeline")
    take_cmd.add_argument("--screenshot", action="store_true")
    a = p.parse_args()
    if a.cmd == "device":
        print(json.dumps(device(json.loads(base64.b64decode(a.metadata)), a.archive)))
        return
    if a.cmd in ("take", "report"):
        if a.cmd == "take":
            if not 100 <= a.period <= a.ms * 1000:
                p.error("Use a period between 100 microseconds and the capture duration")
            take(a)
        tablet(a)
        return
    log = read_bytes(a.log).decode(errors="replace")
    if a.counters:
        counters = read_bytes(a.counters)
        profile = {}
        frames = analyze(log, counters=counters, profile=profile)
        print(json.dumps(dict(profile=profile, **summarize(frames, counters)), indent=2))
        return
    frames = analyze(log)
    for f in frames:
        print({k: v for k, v in f.items() if not isinstance(v, (list, dict))})


if __name__ == "__main__":
    main()
