#!/usr/bin/env python3
"""Compare MiniEngine benchmark runs: summary.py <dir> [name ...]; runs named x-1, x-2 ... are pooled as x."""
import csv, re, sys
from pathlib import Path
from statistics import mean, median


def load(path):
    frames, passes, stack = [], {}, []
    with open(path, newline="") as f:
        for row in csv.reader(f):
            if row[0] == "frame":
                frames.append([float(v) for v in row[1:]])
            elif row[0] == "pass":
                depth = int(row[1])
                stack[depth:] = [row[2]]
                passes["/".join(stack)] = float(row[4])
    gap = sorted(r[0] for r in frames)
    out = {"fps": 1000 * len(gap) / sum(gap), "p50": median(gap), "p99": gap[int(0.99 * (len(gap) - 1))],
           "cpu": median(r[1] for r in frames), "gpu": median(r[2] for r in frames)}
    clk = path.with_suffix(".clk")
    if clk.exists():
        rows = [l.split() for l in clk.read_text().splitlines() if len(l.split()) == 4]
        tail = [r for r in rows if float(r[3]) >= float(rows[-1][3]) - sum(gap) / 1000 - 1][:-4]
        for i, name in enumerate(("core", "top", "ddr")):
            out[name] = mean(int(r[i]) for r in tail) / 1e6 if tail else 0
    return out, passes


def main():
    root = Path(sys.argv[1])
    names = sys.argv[2:] or sorted(p.stem for p in root.glob("*.csv"))
    pool = {}
    for name in names:
        top, passes = load(root / f"{name}.csv")
        print(f"{name:14}", " ".join(f"{k} {v:8.3f}" for k, v in top.items()))
        pool.setdefault(re.sub(r"-\d+$", "", name), []).append((top, passes))
    keys = list(pool)
    print("\nGPU ms".ljust(41), *(f"{k:>10}" for k in keys))
    base = pool[keys[0]]
    for p in base[0][1]:
        vals = [mean(run[1].get(p, 0) for run in pool[k]) for k in keys]
        if max(vals) >= 0.05:
            print(p[-40:].ljust(40), *(f"{v:10.3f}" for v in vals))


if __name__ == "__main__":
    main()
