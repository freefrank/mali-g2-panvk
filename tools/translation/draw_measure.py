"""Run or read forward/reverse PanVK alpha-one, batch-split or wide-tile sweeps on a single ABI."""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
from statistics import median
import subprocess
import time

from measure import vkd3d_build


ORDER = ("dx0", "dx1", "vk0", "vk1")


def sweep(index):
    for direction, order in enumerate((ORDER, ORDER[::-1])):
        for key in order:
            yield f"{index}-{direction}-{key}", key


def parse(path, key, wait_diag=False):
    lines = path.read_text().splitlines()
    api = "d3d12" if key.startswith("dx") else "vulkan"
    header = re.fullmatch(
        rf"draw api={api} abi=([\w-]+) blend=(over|off) size=(\d+)x(\d+) "
        r"layers=(\d+) draws=(\d+) samples=(\d+) warmup=(\d+)( timestamps=0)?(?: inflight=([2-4]))?"
        r"(?: targets=(6))?( grid=64x36)?",
        lines[0] if lines else "")
    if not header or len(lines) < 5:
        raise ValueError(f"invalid draw header in {path}")
    abi, blend = header.groups()[:2]
    width, height, layers, draws, count, warmup = map(int, header.groups()[2:8])
    no_timestamps = header[9] is not None
    depth = int(header[10] or 1)
    targets = int(header[11] or 1)
    verified_end = 2 + depth * targets
    if count < depth or warmup < depth or len(lines) != verified_end + 1 + count:
        raise ValueError(f"invalid slot or sample count in {path}")
    adapter = re.fullmatch(r"adapter=([0-9a-f]{16}|[0-9a-f]{32})", lines[1])
    hashes = {}
    for slot in range(depth):
        suffix = f" slot={slot}" if depth > 1 else ""
        for target in range(targets):
            label = f" target={target}" if targets > 1 else ""
            verified = re.fullmatch(
                rf"verified pixels={width * height} hash=([0-9a-f]{{8}}){suffix}{label}",
                lines[2 + slot * targets + target])
            if not verified or hashes.setdefault(target, verified[1]) != verified[1]:
                raise ValueError(f"missing or inconsistent pixels for slot {slot} target {target} in {path}")
    cpu = re.fullmatch(r"process_ns=(\d+) caller_ns=(\d+) elapsed_ns=(\d+)", lines[verified_end])
    if (not adapter or not int(adapter[1], 16) or not cpu or
            not min(width, height, layers, draws, count, warmup)):
        raise ValueError(f"missing identity, pixels or measurements in {path}")
    rows = []
    diagnostics = []
    if wait_diag and api == "d3d12":
        log = path.with_suffix(".log").read_text(errors="replace")
        diagnostics = [line for line in log.splitlines() if line.startswith("draw_wait")]
        if len(diagnostics) != count:
            raise ValueError(f"missing or extra draw_wait rows for {path}")
    execute, signal = [], []
    for i, line in enumerate(lines[verified_end + 1:]):
        match = re.fullmatch(rf"ns {i} (\d+) (\d+) (\d+) (\d+)", line)
        if not match:
            raise ValueError(f"invalid timing row {i} in {path}")
        record, submit, wait, gpu = map(int, match.groups())
        if i < depth - 1 and wait:
            raise ValueError(f"unexpected wait during pipeline fill in {path} row {i}")
        if no_timestamps and gpu:
            raise ValueError(f"nonzero GPU time with timestamps disabled in {path} row {i}")
        if diagnostics:
            diag = re.fullmatch(rf"draw_wait sample={i} execute_ns=(\d+) signal_ns=(\d+) wait_ns=(\d+)",
                                diagnostics[i])
            if not diag or int(diag[1]) + int(diag[2]) != submit or int(diag[3]) != wait:
                raise ValueError(f"invalid draw_wait row {i} for {path}")
            execute.append(int(diag[1]))
            signal.append(int(diag[2]))
        rows.append((record + submit, wait, gpu, record + submit + wait))
    elapsed = int(cpu[3])
    if min(row[3] for row in rows) == 0 or sum(row[3] for row in rows) > elapsed:
        raise ValueError(f"invalid elapsed interval in {path}")
    identity = dict(abi=abi, adapter=adapter[1], hash=hashes[0], blend=blend,
                    width=width, height=height, layers=layers, draws=draws,
                    samples=count, warmup=warmup)
    if targets > 1:
        identity.update(targets=targets, target_hashes=list(hashes.values()))
    if header[12]:
        identity["grid"] = "64x36"
    if no_timestamps:
        identity["timestamps"] = 0
    stats = dict(elapsed_mean=elapsed / count / 1000)
    if depth > 1:
        identity["inflight"] = depth
        steady = rows[depth - 1:-1]
        stats.update(fill_submit=sum(r[0] for r in rows[:depth - 1]) / 1000,
                     steady_mean=sum(r[3] for r in steady) / len(steady) / 1000 if steady else None,
                     drain_wait=rows[-1][1] / 1000)
    for name, values in zip(("record_submit", "wait", "gpu", "batch"), zip(*rows)):
        stats[name] = None if name == "gpu" and not min(values) else median(values) / 1000
    if diagnostics:
        stats.update(execute=median(execute) / 1000, signal=median(signal) / 1000)
    return identity, stats


def report(folder, index, require_vkd3d, batch_split=False, wait_diag=False, wide_tile=False):
    # Before draw_mode.json, both sweeps used the same file names.
    mode = folder / "draw_mode.json"
    if mode.exists():
        saved = json.loads(mode.read_text())
        if (not isinstance(saved, dict) or saved.keys() not in (
                {"batch_split", "wait_diag"}, {"batch_split", "wait_diag", "wide_tile"}) or
                not all(isinstance(v, bool) for v in saved.values())):
            raise ValueError(f"invalid sweep mode in {mode}")
        if ((batch_split and not saved["batch_split"]) or (wait_diag and not saved["wait_diag"]) or
                (wide_tile and not saved.get("wide_tile"))):
            raise ValueError(f"requested sweep mode differs from {mode}")
        batch_split, wait_diag = saved["batch_split"], saved["wait_diag"]
        wide_tile = saved.get("wide_tile", False)
    if batch_split and wide_tile:
        raise ValueError("cannot vary two driver switches at once")
    identity = build = None
    runs = {key: [] for key in ORDER}
    for stem, key in sweep(index):
        case, stats = parse(folder / (stem + ".txt"), key, wait_diag)
        if identity is not None and identity != case:
            raise ValueError(f"mismatched ABI, device, workload, timestamps, depth or output in {stem}")
        identity = case
        if require_vkd3d and key.startswith("dx"):
            version = vkd3d_build(folder / (stem + ".log"))
            if build is not None and version != build:
                raise ValueError("vkd3d-proton changed within the sweep")
            build = version
        runs[key].append(stats)
    results = {}
    for key, pair in runs.items():
        results[key] = {name: [round(row[name], 3) if row[name] is not None else None
                               for row in pair] for name in pair[0]}
    if batch_split:
        identity.update(sweep="PANVK_G2_BATCH_SPLIT", alpha_one=1)
    if wide_tile:
        if identity.get("targets") != 6:
            raise ValueError("wide-tile sweeps require six targets")
        identity.update(sweep="PANVK_G2_WIDE_TILE", alpha_one=1)
    if wait_diag:
        identity["wait_diag"] = True
    return dict(**identity, vkd3d_proton=build, units="us per batch", runs=results)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("target", choices=("wine", "linux-arm64", "linux-host", "read"))
    p.add_argument("out", type=Path)
    p.add_argument("--bin", type=Path, default=Path(__file__).parent)
    p.add_argument("--prefix", default="", help="loader and arguments, shared by both APIs")
    p.add_argument("--index", type=int, default=0, help="case number when reading saved output")
    p.add_argument("--require-vkd3d", action="store_true")
    p.add_argument("--inflight", type=int, choices=range(1, 5),
                   help="batches in flight, or expected depth when reading")
    p.add_argument("--targets", type=int, choices=(1, 6))
    p.add_argument("--grid", action="store_true", help="use a 64 by 36 grid per layer")
    switches = p.add_mutually_exclusive_group()
    switches.add_argument("--wide-tile", action="store_true",
                          help="vary PANVK_G2_WIDE_TILE on six targets with alpha-one enabled")
    switches.add_argument("--batch-split", action="store_true",
                   help="vary PANVK_G2_BATCH_SPLIT with alpha-one enabled, or label old logs this way")
    p.add_argument("--wait-diag", action="store_true",
                   help="enable and validate D3D12 execute, signal and wait timings")
    p.add_argument("--no-timestamps", action="store_true",
                   help="disable GPU timestamps on both clients, or require this mode when reading")
    p.add_argument("--draw", nargs=6, metavar=("BLEND", "W", "H", "LAYERS", "DRAWS", "SAMPLES"))
    args = p.parse_args()
    if args.target == "read":
        if args.draw or args.index < 0:
            p.error("read expects a nonnegative case index and no --draw")
    else:
        if args.wide_tile and args.targets != 6:
            p.error("--wide-tile needs --targets 6")
        if not args.draw or args.index:
            p.error("new sweeps need --draw and use case index 0")
        if int(args.draw[5]) < (args.inflight or 1):
            p.error("samples must cover every in-flight slot")
        suffix = {"wine": ".exe", "linux-arm64": "-arm64", "linux-host": "-host"}[args.target]
        args.out.mkdir()
        (args.out / "draw_mode.json").write_text(json.dumps(
            dict(batch_split=args.batch_split, wait_diag=args.wait_diag, wide_tile=args.wide_tile)) + "\n")
        with (args.out / "times").open("x") as times:
            for stem, key in sweep(0):
                env = dict(os.environ, PANVK_G2_ALPHA_ONE="1" if args.batch_split or args.wide_tile else key[-1],
                           PANVK_G2_WIDE_TILE=key[-1] if args.wide_tile else "0",
                           PANVK_G2_BATCH_SPLIT=key[-1] if args.batch_split else "0",
                           DX_BENCH_WAIT_DIAG="1" if args.wait_diag else "0", VKD3D_DEBUG="info",
                           MESA_SHADER_CACHE_DISABLE="1", VKD3D_SHADER_CACHE_PATH="0")
                exe = args.bin.resolve() / ("draw_" + key[:2] + suffix)
                command = [*shlex.split(args.prefix), str(exe), *args.draw]
                if args.no_timestamps:
                    command.append("--no-timestamps")
                if args.inflight:
                    command.append(f"--inflight={args.inflight}")
                if args.targets:
                    command.append(f"--targets={args.targets}")
                if args.grid:
                    command.append("--grid")
                with (args.out / (stem + ".txt")).open("xb") as stdout, \
                     (args.out / (stem + ".log")).open("xb") as stderr:
                    start = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                    subprocess.run(command, env=env, stdout=stdout, stderr=stderr,
                                   timeout=120, check=True)
                    end = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                print(stem, start, end, file=times, flush=True)
    result = report(args.out, args.index, args.require_vkd3d, args.batch_split, args.wait_diag, args.wide_tile)
    if (args.target != "read" or args.targets) and result.get("targets", 1) != (args.targets or 1):
        raise ValueError("unexpected number of colour targets")
    if (args.target != "read" or args.grid) and args.grid != ("grid" in result):
        raise ValueError("unexpected grid mode")
    if (args.target != "read" or args.inflight) and result.get("inflight", 1) != (args.inflight or 1):
        raise ValueError("unexpected client in-flight depth")
    if args.target != "read":
        workload = [result[k] for k in ("width", "height", "layers", "draws", "samples")]
        if (result["abi"] != args.target or result["blend"] != args.draw[0] or
                workload != list(map(int, args.draw[1:]))):
            raise ValueError("unexpected client ABI or workload")
    if (args.target != "read" or args.no_timestamps) and args.no_timestamps != (result.get("timestamps") == 0):
        raise ValueError("unexpected client timestamp mode")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
