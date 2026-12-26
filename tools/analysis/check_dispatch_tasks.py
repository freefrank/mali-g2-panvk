"""Re-record the v15 TASK_THREADS=3 vs 2 buffer candidates on fakekbase.

Run in Linux with the QEMU, SYSROOT and CLANG settings of tools/fakekbase/run.sh.
The corpus contains spv/*.spv and one csbench_window shaderdb directory per
PAN_G2_BDA_PUSH setting. The first setting must match the capture. Counts are
weighted by direct CPU dispatch records, not GPU durations or submitted jobs.
"""
import argparse
from collections import Counter, defaultdict
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from csbench_window import pipelines
from frame_capture import read_bytes


RUN = Path(__file__).resolve().parents[1] / "fakekbase/run.sh"
DIRECT = re.compile(r" dispatch (\d+x\d+x\d+) sh=([0-9a-f]{8}) wg=(\d+x\d+x\d+) "
                    r"glob=\d+ tls=(\d+) wls=(\d+)\b")


def candidates(text, before):
    # The 16-core XRing mask needs at least four tasks/core after pairing.
    direct = DIRECT.findall(text)
    if not direct or len(direct) != len(re.findall(r" dispatch \d+x", text)):
        raise ValueError("Missing or incomplete direct dispatch records")
    counts = Counter()
    for grid, shader, wg, tls, wls in direct:
        x, y, z = map(int, grid.split("x"))
        if x >= 8 * 16 and y == z == 1 and wg == "64x1x1" and tls == wls == "0":
            counts[shader, x] += 1
    sizes = defaultdict(set)
    for line in text.splitlines():
        if line.startswith(" pprofcs "):
            _, _, shader, size, wg, grid, flags, *_ = line.split()
            if flags.endswith("d"):
                sizes[shader, wg, grid].add(int(size))
    names = defaultdict(list)
    for name, info in before.items():
        names[info["hash"], info["size"]].append(name)
    rows = []
    for (shader, x), count in sorted(counts.items()):
        lengths = sizes[shader, "64x1x1", f"{x}x1x1"]
        row = dict(hash=shader, x=x, dispatches=count)
        if len(lengths) != 1:
            row["unmatched"] = "ambiguous size" if lengths else "missing size"
        else:
            row["size"] = size = next(iter(lengths))
            matches = names[shader, size]
            if len(matches) == 1:
                row["name"] = matches[0]
            else:
                row["unmatched"] = "ambiguous binary" if matches else "missing binary"
        rows.append(row)
    return len(direct), rows


def record(args, tmp, push, setting, name, x, info):
    trace = tmp / "events"
    trace.write_text("")
    env = dict(os.environ, BUILD=str(tmp / "fake"), NOFAKE="", FAKEKBASE_XRING_MASK="1",
               CSB_N="0", CSB_R="0", CSB_ROBUST="1", CSB_RECORD_ONLY="1", CSB_STATS="1",
               PANVK_G2_DIAGNOSTICS="1", PANVK_G2_TRACE="1", PANVK_G2_TRACE_WINDOW="0",
               PANVK_G2_TRACE_AFTER_S="0", PANVK_G2_TRACE_FILE=str(trace), PANVK_G2_MARK="1",
               PANVK_G2_TASK_THREADS=str(setting), PAN_G2_BDA_PUSH=str(push))
    spv = args.corpus / "spv" / name
    proc = subprocess.run(["sh", RUN, args.driver, args.bench, args.driver, f"{spv}:{x},1,1"],
                          text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    log = trace.read_text()
    marks = re.findall(r"compiled ([0-9a-f]+) \((\d+) bytes\) from ([0-9a-f]+)", proc.stdout)
    if (proc.returncode or "recorded" not in proc.stdout.splitlines() or
            marks != [(info["hash"], str(info["size"]), info["source"])] or
            DIRECT.findall(log) != [(f"{x}x1x1", info["hash"], "64x1x1", "0", "0")]):
        raise ValueError(f"Unverified recording {name} push={push} setting={setting}\n{proc.stdout}\n{log}")
    changes = [line.split(" compute task ")[1] for line in log.splitlines() if " compute task " in line]
    if changes and (setting != 3 or changes != [f"{x}x1 groups=1->2"]):
        raise ValueError(f"Unexpected task change {name} push={push} setting={setting}: {changes}")
    return bool(changes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("events", "corpus", "driver", "bench"):
        parser.add_argument(key, type=Path)
    parser.add_argument("--push", type=int, nargs="+", default=[197, 453])
    args = parser.parse_args()
    db = {push: pipelines(args.corpus / str(push)) for push in args.push}
    before = db[args.push[0]]
    total, rows = candidates(read_bytes(args.events).decode(), before)
    matched = 0
    changed = {push: 0 for push in db}
    with tempfile.TemporaryDirectory() as tmp:
        for row in rows:
            if "name" not in row:
                continue
            name = row["name"]
            row["source"] = before[name]["source"]
            row["replay"] = {}
            for push, shaders in db.items():
                if name not in shaders or shaders[name]["source"] != row["source"]:
                    raise ValueError(f"Missing or changed source for {name} push={push}")
                info = shaders[name]
                hits = {s: record(args, Path(tmp), push, s, name, row["x"], info) for s in (2, 3)}
                row["replay"][push] = dict(hash=info["hash"], paired=hits)
                if hits[3]:
                    changed[push] += row["dispatches"]
            matched += row["dispatches"]
    eligible = sum(row["dispatches"] for row in rows)
    minimum_pct = {push: round(count * 100 / total, 4) for push, count in changed.items()}
    print(json.dumps(dict(direct=total, candidates=eligible, matched=matched,
                          unmatched=eligible - matched, changed=changed,
                          changed_pct_of_direct_lower_bound=minimum_pct, rows=rows), indent=2))


if __name__ == "__main__":
    main()
