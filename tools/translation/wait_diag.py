"""Read optional DX_BENCH_WAIT_DIAG=1 or 2 stderr logs with matching probe stdout.

Usage: python3 wait_diag.py result-directory [another-directory-or-log ...]
Each .log needs its matching .txt. Directory inputs include all D3D12 probes;
missing or incomplete diagnostics are errors. Output keeps each process separate.
Version 2 groups regular samples by readiness and reports the final drain separately.
"""
import argparse
import json
from pathlib import Path
import re
import statistics

from measure import parse as parse_probe


PREFIX = "dx_wait_diag "
HEADER = re.compile(
    r"dx_wait_diag v=1 mode=(chain|split) groups=(\d+) dispatches=(\d+) "
    r"samples=(\d+) warmup=(\d+) shared=([01]) fast_iterations=(\d+) fast_warmup=(\d+)")
HEADER_V2 = re.compile(HEADER.pattern.replace("v=1", "v=2") + r" inflight=([1-4])")
ROW = re.compile(
    r"dx_wait_diag sample=(\d+) execute_enqueue_ns=(\d+) "
    r"signal_enqueue_ns=(\d+) null_wait_ns=(\d+)")
ROW_V2 = re.compile(ROW.pattern + r" query_ns=(\d+) target=(\d+) completed=(\d+)")
FAST = re.compile(r"dx_wait_diag fast_iterations=(\d+) fast_elapsed_ns=(\d+)")
FIELDS = ("execute_enqueue", "signal_enqueue", "null_wait")


def parse(log, stdout):
    lines = [line for line in log.splitlines() if line.startswith(PREFIX)]
    header = HEADER.fullmatch(lines[0]) if lines else None
    readiness = False
    inflight = None
    if not header and lines:
        header = HEADER_V2.fullmatch(lines[0])
        if header:
            readiness = True
            inflight = int(header[9])
    if not header:
        raise ValueError("missing or unsupported wait diagnostic header")
    key, api, original, _ = parse_probe(stdout, inflight=inflight)
    if api != "d3d12":
        raise ValueError("wait diagnostics require D3D12 probe stdout")
    mode = header[1]
    groups, dispatches, count, warmup, shared, iterations, fast_warmup = map(int, header.groups()[1:8])
    if (mode, groups, dispatches, count, warmup, bool(shared)) != (*key[1:6], key[8]):
        raise ValueError("wait diagnostic workload differs from stdout")
    if len(lines) != count + 2 or not iterations:
        raise ValueError("incomplete or duplicated wait diagnostics")
    rows = []
    previous_completed = previous_target = warmup + 1
    for i, line in enumerate(lines[1:-1]):
        match = (ROW_V2 if readiness else ROW).fullmatch(line)
        if not match or int(match[1]) != i:
            raise ValueError("missing or reordered wait diagnostic row")
        row = tuple(map(int, match.groups()[1:]))
        execute, signal, wait = row[:3]
        query = row[3] if readiness else 0
        if execute + signal != original[i][1] or query + wait != original[i][2]:
            raise ValueError("wait diagnostic timing differs from stdout")
        if readiness:
            _, target, completed = row[3:]
            serial = 2 + warmup + i
            expected_target = (serial if i == count - 1 else
                               0 if i + 1 < inflight else serial - inflight + 1)
            if target != expected_target:
                raise ValueError("wait diagnostic fence target differs from queue schedule")
            if not target:
                if completed or query or wait:
                    raise ValueError("no-wait diagnostic must have zero query, wait and completed value")
            else:
                if not max(previous_completed, previous_target) <= completed <= serial:
                    raise ValueError("invalid or decreasing wait diagnostic completed value")
                previous_completed, previous_target = completed, target
        rows.append(row)
    fast = FAST.fullmatch(lines[-1])
    if not fast or int(fast[1]) != iterations or not int(fast[2]):
        raise ValueError("invalid or incomplete completed-fence measurement")
    result = dict(abi=key[0], mode=mode, groups=groups, dispatches=dispatches,
                  samples=count, warmup=warmup, shared=bool(shared), hash=key[6],
                  adapter=key[7], rows=rows, fast_iterations=iterations,
                  fast_warmup=fast_warmup, fast_elapsed_ns=int(fast[2]))
    if readiness:
        result.update(version=2, inflight=inflight)
    return result


def timing_summary(rows, fields=FIELDS):
    result = {}
    for i, field in enumerate(fields):
        values = sorted(row[i] for row in rows)
        result[field] = dict(
            median_us=round(statistics.median(values) / 1000, 6) if values else None,
            p95_us=round(values[(95 * len(values) - 1) // 100] / 1000, 6) if values else None,
            mean_us=round(statistics.mean(values) / 1000, 6) if values else None)
    return result


def summarize(run):
    result = {key: value for key, value in run.items() if key != "rows"}
    rows = run["rows"]
    if run.get("version") == 2:
        fields = (*FIELDS, "query", "wait")
        timings = [row[:4] + (row[2] + row[3],) for row in rows]
        result.update(timing_summary(timings, fields))
        groups = {name: [] for name in ("ready", "pending", "no_wait")}
        for row, timing in zip(rows[:-1], timings[:-1]):
            status = "no_wait" if not row[4] else "ready" if row[5] >= row[4] else "pending"
            groups[status].append(timing)
        result["wait_groups"] = {name: dict(count=len(values), **timing_summary(values, fields))
                                 for name, values in groups.items()}
        final = rows[-1]
        result["final_drain"] = dict(
            count=1, status="ready" if final[5] >= final[4] else "pending",
            target=final[4], completed=final[5], **timing_summary(timings[-1:], fields))
    else:
        result.update(timing_summary(rows))
    result["completed_null_mean_us"] = round(run["fast_elapsed_ns"] / run["fast_iterations"] / 1000, 6)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", type=Path, nargs="+")
    args = parser.parse_args()
    logs = []
    for path in args.paths:
        if path.is_dir():
            found = []
            candidates = set(path.glob("*.log"))
            candidates.update(p.with_suffix(".log") for p in path.glob("*-dx*.txt"))
            for candidate in sorted(candidates):
                stdout = candidate.with_suffix(".txt")
                if re.search(r"-dx\d*$", candidate.stem):
                    if not stdout.is_file() or not candidate.is_file():
                        raise ValueError(f"incomplete D3D12 probe pair for {candidate}")
                    found.append(candidate)
                elif stdout.is_file():
                    output = stdout.read_text()
                    depth = re.search(r" inflight=(\d+)$", output.splitlines()[0] if output else "")
                    if parse_probe(output, inflight=int(depth[1]) if depth else None)[1] == "d3d12":
                        found.append(candidate)
            if not found:
                raise ValueError(f"no D3D12 probe logs in {path}")
            logs.extend(found)
        else:
            logs.append(path)
    runs = []
    for log in logs:
        try:
            run = parse(log.read_text(errors="replace"), log.with_suffix(".txt").read_text())
            runs.append(dict(log=log.as_posix(), **summarize(run)))
        except (ValueError, OSError) as exc:
            raise ValueError(f"{log}: {exc}") from exc
    print(json.dumps(dict(schema=1, units="microseconds", runs=runs), separators=(",", ":")))


if __name__ == "__main__":
    main()
