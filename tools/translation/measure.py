"""Run paired Vulkan/D3D12 batches or summarize saved output on the tablet."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import statistics
import subprocess


def parse(text, *, inflight=None):
    lines = text.splitlines()
    elapsed = None
    if inflight is not None:
        suffix = f" inflight={inflight}"
        if inflight not in range(1, 5) or len(lines) < 5 or not lines[0].endswith(suffix):
            raise ValueError("missing or mismatched queue depth")
        lines[0] = lines[0][:-len(suffix)]
        lines[3], _, duration = lines[3].rpartition(" elapsed_ns=")
        if not re.fullmatch(r"[0-9]+", duration) or not int(duration):
            raise ValueError("missing elapsed time including queue drain")
        elapsed = int(duration)
    m = re.fullmatch(r"bench api=(vulkan|vulkan-uav|d3d12) abi=([\w-]+) mode=(chain|split) "
                     r"groups=(\d+) dispatches=(\d+) samples=(\d+) warmup=(\d+)( shared=1)?",
                     lines[0] if lines else "")
    if not m or len(lines) < 5:
        raise ValueError("missing probe header or timing rows")
    api, abi, mode = m.groups()[:3]
    groups, dispatches, count, warmup = map(int, m.groups()[3:7])
    shared = bool(m[8])
    identity = re.fullmatch(r"adapter=([0-9a-f]{16}|[0-9a-f]{32})", lines[1])
    if not identity or not int(identity[1], 16):
        raise ValueError("missing GPU identity")
    sig = re.fullmatch(r"verified words=(\d+) hash=([0-9a-f]{8})", lines[2])
    cpu = re.fullmatch(r"process_ns=(\d+)(?: caller_ns=(\d+))?", lines[3])
    words = groups * 64 * (dispatches if mode == "split" else 1)
    if not sig or int(sig[1]) != words or not cpu or len(lines) != count + 4 or not count:
        raise ValueError("incomplete output or invalid verification")
    rows = []
    for i, line in enumerate(lines[4:]):
        row = re.fullmatch(r"ns (\d+) (\d+) (\d+) (\d+) (\d+)", line)
        if not row or int(row[1]) != i:
            raise ValueError("missing or reordered timing row")
        record, submit, wait, gpu = map(int, row.groups()[1:])
        if not record + submit + wait:
            raise ValueError("empty timing interval")
        rows.append((record, submit, wait, gpu, record + submit + wait, record + submit))
    key = abi, mode, groups, dispatches, count, warmup, sig[2], identity[1], shared
    process, caller = int(cpu[1]), int(cpu[2] or 0)
    # The process clock brackets the caller clock. Coarse or inconsistent
    # counters cannot reliably split this interval across threads.
    other = process - caller if 0 < caller <= process else None
    clocks = {"process": process or None, "caller": caller or None, "other_threads": other}
    if elapsed is not None:
        if any(row[3] for row in rows) or sum(row[4] for row in rows) > elapsed:
            raise ValueError("unexpected GPU timestamp or incomplete measurement interval")
        clocks["elapsed"] = elapsed
        key += (inflight,)
    return key, api, rows, clocks


def summarize(runs, dx_gcm_ab=False):
    key = runs[0][0]
    if any(r[0] != key for r in runs):
        raise ValueError("GPU, workload, ABI or output hashes differ")
    apis = ["vulkan", "d3d12"]
    if len(runs) == (8 if dx_gcm_ab else 6):
        apis.insert(1, "vulkan-uav")
    if dx_gcm_ab:
        apis.append("d3d12-36")
    if [r[1] for r in runs] != apis + apis[::-1]:
        raise ValueError("missing or reordered API runs")
    abi, mode, groups, dispatches, count, warmup, digest, adapter, shared = key[:9]
    result = dict(abi=abi, mode=mode, shared=shared, groups=groups, dispatches=dispatches,
                  samples_per_run=count, warmup=warmup, hash=digest, adapter=adapter)
    interval = "iteration" if len(key) > 9 else "batch"
    if interval == "iteration":
        result["inflight"] = key[9]
    fields = ("record", "submit", "wait", "gpu", interval, "record_submit")
    cpu_ns = {}
    for api in apis:
        pair = [r for r in runs if r[1] == api]
        rows = pair[0][2] + pair[1][2]
        metrics = {}
        for i, name in enumerate(fields):
            vals = sorted(row[i] for row in rows)
            # Zero denotes an unavailable GPU clock, never free GPU work.
            if name == "gpu" and not vals[0]:
                metrics[name] = None
                continue
            metrics[name] = [round(statistics.median(vals) / 1000, 3),
                             round(vals[(95 * len(vals) - 1) // 100] / 1000, 3)]
        metrics[f"run_{interval}_medians"] = [
            round(statistics.median(row[4] for row in r[2]) / 1000, 3) for r in pair]
        if "elapsed" in pair[0][3]:
            metrics["run_elapsed_mean_us"] = [round(r[3]["elapsed"] / count / 1000, 3)
                                               for r in pair]
        cpu_ns[api] = {}
        for clock in pair[0][3]:
            values = [r[3][clock] for r in pair]
            total = None if None in values else sum(values)
            cpu_ns[api][clock] = total
            metrics[clock + "_mean"] = (round(total / len(rows) / 1000, 3)
                                        if total is not None else None)
        result[api] = metrics

    def compare(label, lhs, rhs):
        a, b = result[lhs], result[rhs]
        for index, suffix in enumerate(("median_us", "p95_us")):
            result[f"{label}_{suffix}"] = {
                k: round(a[k][index] - b[k][index], 3) if a[k] and b[k] else None
                for k in fields}
        # Pair APIs within each sweep so opposite signs are visible after pooling.
        runs_key = f"run_{interval}_medians"
        result[f"{label}_{runs_key}_us"] = [
            round(x - y, 3) for x, y in zip(a[runs_key], b[runs_key])]
        for clock, x in cpu_ns[lhs].items():
            y = cpu_ns[rhs][clock]
            result[f"{label}_{clock}_mean_us"] = (
                round((x - y) / (2 * count * 1000), 3)
                if x is not None and y is not None else None)

    compare("dx_minus_vk", "d3d12", "vulkan")
    if dx_gcm_ab:
        compare("dx36_minus_dx4", "d3d12-36", "d3d12")
        compare("dx36_minus_vk", "d3d12-36", "vulkan")
    if "vulkan-uav" in apis:
        compare("uav_minus_vk", "vulkan-uav", "vulkan")
        compare("dx_minus_uav", "d3d12", "vulkan-uav")
    return result


def vkd3d_build(log):
    builds = set(re.findall(r"vkd3d_instance_init:\s+vkd3d-proton - build: ([^\r\n]+)",
                            log.read_text(errors="replace")))
    if len(builds) != 1:
        raise ValueError(f"missing or ambiguous vkd3d-proton build in {log}")
    build = builds.pop().strip().removesuffix(".")
    if not build:
        raise ValueError(f"empty vkd3d-proton build in {log}")
    return build


def panvk_stats(path):
    """One short probe, one process, one reporting interval including teardown."""
    rows = []
    for line in path.read_text(errors="replace").splitlines():
        match = re.fullmatch(r"PANVK_G2_V1 pid=(\d+) tid=\d+ t=[\d.]+ "
                             r"(submitstat final|submitstat|latstat per_s) (.*)", line)
        if match:
            rows.append(match.groups())
    if ([tag for _, tag, _ in rows] != ["submitstat final", "submitstat", "latstat per_s"]
            or len({pid for pid, _, _ in rows}) != 1):
        raise ValueError(f"expected one complete PanVK interval in {path}")
    try:
        counts = dict(item.split("=") for item in rows[0][2].split())
        lat = dict(item.split("=") for item in rows[2][2].split())
        keys = "interval_ns submissions signalling waits hops evts csfwaits pollhits".split()
        result = {k: int(counts[k]) for k in keys}
        if (min(result.values()) < 0 or not result["interval_ns"] or not result["submissions"]
                or result["signalling"] > result["submissions"]):
            raise ValueError
        for k in ("waits", "hops", "evts", "csfwaits", "pollhits"):
            if abs(int(lat[k]) - result[k] * 1e9 / result["interval_ns"]) > 0.50001:
                raise ValueError
        for k, unit in (("wait", "ms"), ("hop", "us"), ("evt", "us"), ("csfwait", "ms")):
            key = f"{k}_{unit}"
            value = float(lat[key])
            if not 0 <= value < float("inf"):
                raise ValueError
            result[key] = value if result[k + "s"] else None
        result["inflight_limit"] = int(lat["inflight_limit"])
        return result
    except (KeyError, ValueError, OverflowError) as exc:
        raise ValueError(f"invalid PanVK statistics in {path}") from exc


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("target", choices=("linux-host", "linux-arm64", "windows", "wine", "read"))
    p.add_argument("out", type=Path)
    p.add_argument("--bin", type=Path, default=Path(__file__).parent)
    p.add_argument("--prefix", default="", help="loader and arguments, e.g. wine64")
    p.add_argument("--linuxfs", type=Path, help="DroidDeck Linux filesystem root")
    p.add_argument("--driver", type=Path, help="absolute path to Linux PanVK")
    p.add_argument("--uav", action="store_true", help="include the broad Vulkan barrier control for chain")
    p.add_argument("--split-uav", action="store_true", help="also compare a broad barrier at the end of split")
    p.add_argument("--panvk-stats", action="store_true",
                   help="collect per-process waits for short PanVK probes (one interval per run)")
    p.add_argument("--inflight", type=int, choices=range(1, 5),
                   help="measure queue throughput without GPU timestamp queries")
    p.add_argument("--require-vkd3d", action="store_true",
                   help="check that every DX12 log identifies the same vkd3d-proton build")
    p.add_argument("--dx-gcm-ab", action="store_true",
                   help="ARM64 PanVK shared workload: compare DX12 GCM 4 and 36 with fixed Vulkan controls")
    p.add_argument("--workload", choices=("basic", "shared", "both"),
                   help="basic by default, auto-detected when reading saved runs")
    p.add_argument("--samples", type=int, default=31, choices=range(1, 257), metavar="N")
    args = p.parse_args()
    target = args.target
    if args.panvk_stats and target not in ("linux-arm64", "wine", "read"):
        p.error("--panvk-stats requires linux-arm64, wine or read")
    prefix = shlex.split(args.prefix)
    ab_file = args.out / "dx-gcm-ab.json"
    if target == "read" and ab_file.is_file():
        args.dx_gcm_ab = True
    if target == "read" and args.inflight is None:
        first = next(args.out.glob("*-0-vk.txt"), None)
        if first:
            depth = re.search(r" inflight=([1-4])$", first.read_text(), re.MULTILINE)
            if depth:
                args.inflight = int(depth[1])
    if args.dx_gcm_ab:
        if target != "read" and (target != "linux-arm64" or not args.driver):
            p.error("--dx-gcm-ab requires the Linux ARM64 driver")
        if args.workload not in (None, "shared"):
            p.error("--dx-gcm-ab is limited to the shared workload")
        args.workload, args.uav = "shared", True
    if args.linuxfs or args.driver:
        if target != "linux-arm64" or prefix or not (args.driver and args.linuxfs):
            p.error("--linuxfs and --driver belong together on linux-arm64 without --prefix")
        if not args.driver.is_absolute() or not args.driver.is_file():
            p.error("--driver must be an existing absolute path")
    if target == "wine" and not prefix:
        p.error("supply a DroidDeck Wine launcher via --prefix")
    if target != "read":
        args.out.mkdir(parents=True, exist_ok=False)
    if args.linuxfs:
        lib = args.linuxfs.resolve() / "usr/lib/aarch64-linux-gnu"
        prefix = [str(lib / "ld-linux-aarch64.so.1"), "--library-path", f"{args.bin.resolve()}:{lib}"]
        manifest = args.out.resolve() / "icd.json"
        manifest.write_text(json.dumps({"file_format_version": "1.0.0", "ICD": {
            "library_path": str(args.driver), "api_version": "1.3.0"}}))
        os.environ.update(VK_DRIVER_FILES=str(manifest), VK_ICD_FILENAMES=str(manifest),
                          VK_LOADER_LAYERS_DISABLE="~all~", VKD3D_SHADER_CACHE_PATH="0",
                          MESA_SHADER_CACHE_DISABLE="1")
        files = [args.driver, args.bin / "vk-arm64", args.bin / "dx-arm64",
                 args.bin / "libvkd3d-proton-d3d12.so", args.bin / "libvkd3d-proton-d3d12core.so"]
        (args.out / "sha256.json").write_text(json.dumps({
            f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in files}, indent=2))
    report = {"units": "microseconds per batch", "pairs": ["median", "p95"], "cases": []}
    if args.dx_gcm_ab:
        settings = {"vk": 4, "uav": 4, "dx": 4, "dx36": 36}
        if target == "read":
            if json.loads(ab_file.read_text()) != settings:
                raise ValueError("unexpected GCM controls")
        else:
            ab_file.write_text(json.dumps(settings))
        report["PAN_G2_GCM_VN"] = settings
    workload = args.workload or "basic"
    if target == "read" and not args.workload and any(args.out.glob("shared-*.txt")):
        workload = "both" if any(args.out.glob("chain-*.txt")) else "shared"
    cases = []
    if workload != "shared":
        cases.extend([(1, False), (256, False)])
    if workload != "basic":
        cases.append((256, True))
    dispatches = 128
    for mode in ("chain", "split"):
        for groups, shared in cases:
            runs = []
            order = ["vk", "dx"]
            if args.dx_gcm_ab:
                order.append("dx36")
            name = ("shared-" if shared else "") + f"{mode}-{groups}"
            wide = args.uav if mode == "chain" else args.split_uav
            if wide or (target == "read" and (args.out / f"{name}-1-uav.txt").exists()):
                order.insert(1, "uav")
            for i, exe in enumerate(order + order[::-1]):
                stem = args.out / f"{name}-{i}-{exe}"
                path = stem.with_suffix(".txt")
                trace = stem.with_suffix(".trace")
                if target != "read":
                    suffix = {"linux-host": "-host", "linux-arm64": "-arm64"}.get(target, ".exe")
                    binary = "vk" if exe in ("vk", "uav") else "dx"
                    cmd = prefix + [str((args.bin / (binary + suffix)).resolve()),
                                    f"{mode}-uav" if exe == "uav" else mode, str(groups),
                                    str(dispatches), str(args.samples)]
                    if shared:
                        cmd.append("--shared")
                    if args.inflight:
                        cmd.append(f"--inflight={args.inflight}")
                    env = (dict(os.environ, PAN_G2_GCM_VN=str(settings[exe]))
                           if args.dx_gcm_ab else None)
                    if args.require_vkd3d and binary == "dx":
                        env = dict(os.environ if env is None else env, VKD3D_DEBUG="info")
                    if args.panvk_stats:
                        trace.touch(exist_ok=False)
                        env = dict(os.environ if env is None else env, PANVK_G2_DIAGNOSTICS="1",
                                   PANVK_G2_TRACE="1", PANVK_G2_TRACE_FILE=str(trace.absolute()),
                                   PANVK_G2_TRACE_AFTER_S="3600", PANVK_G2_TRACE_WINDOW="0")
                    with path.open("xb") as out, stem.with_suffix(".log").open("xb") as log:
                        subprocess.run(cmd, stdout=out, stderr=log, env=env, check=True, timeout=90)
                run = parse(path.read_text(), inflight=args.inflight)
                if args.require_vkd3d and run[1] == "d3d12":
                    build = vkd3d_build(stem.with_suffix(".log"))
                    if report.setdefault("vkd3d_proton", build) != build:
                        raise ValueError(f"mixed vkd3d-proton builds in {args.out}")
                if exe == "dx36":
                    if run[1] != "d3d12":
                        raise ValueError(f"expected DX12 in {path}")
                    run = (run[0], "d3d12-36", run[2], run[3])
                if (run[0][1:4] != (mode, groups, dispatches) or run[0][8] != shared or
                        (target != "read" and (run[0][0] != target or run[0][4] != args.samples))):
                    raise ValueError(f"wrong executable or parameters in {path}")
                runs.append(run)
                if args.panvk_stats:
                    report.setdefault("panvk_stats", {})[stem.name] = panvk_stats(trace)
            report["cases"].append(summarize(runs, args.dx_gcm_ab))
    if len({(case["abi"], case["adapter"]) for case in report["cases"]}) != 1:
        raise ValueError("mixed GPUs or runtime ABIs")
    summary = json.dumps(report, separators=(",", ":"))
    if target != "read":
        (args.out / "summary.json").write_text(summary + "\n")
    print(summary)


if __name__ == "__main__":
    main()
