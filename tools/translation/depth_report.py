"""Compare measure.py --inflight N --require-vkd3d reports.

Elapsed means include the final drain. Record + submit and wait are separate
iteration medians, not additive parts of elapsed time. At depth > 1 a wait
may retire an earlier batch. Positive differences mean DX12 took longer.
"""
import argparse
import json
import math
from pathlib import Path
import re


def difference(case, reference, label):
    dx, vk = case["d3d12"], case[reference]
    a, b = dx["run_elapsed_mean_us"], vk["run_elapsed_mean_us"]
    for api, runs in ((dx, a), (vk, b)):
        if (len(runs) != 2 or not all(math.isfinite(v) and v > 0 for v in runs) or
                not math.isclose(api["elapsed_mean"], sum(runs) / 2, abs_tol=0.00101)):
            raise ValueError("expected consistent forward and reverse elapsed times")
    # measure.py preserves chronological order within each API, including
    # the reverse sweep: VK, [UAV], DX, DX, [UAV], VK.
    first, second = (round(x - y, 3) for x, y in zip(a, b))
    # measure.py computes this difference before rounding the two API means.
    delta = case[label + "_elapsed_mean_us"]
    if not math.isclose(delta, (first + second) / 2, abs_tol=0.00151):
        raise ValueError("elapsed difference disagrees with the two sweeps")
    medians = case[label + "_median_us"]
    return dict(elapsed_mean_us=delta, forward_us=first, reverse_us=second,
                same_direction=first * second > 0,
                record_submit_median_us=medians["record_submit"],
                wait_median_us=medians["wait"])


def compare(reports):
    devices, hashes, workloads = {}, {}, {}
    revision = None
    for report in reports:
        if not isinstance(report, dict) or not isinstance(report.get("cases"), list):
            raise ValueError("expected a measure.py JSON report")
        if report["units"] != "microseconds per batch" or report["pairs"] != ["median", "p95"]:
            raise ValueError("unexpected time units or statistics")
        build = report.get("vkd3d_proton", "")
        match = re.fullmatch(r"([0-9a-f]{7,40})(?:\+)?(?: \([^)]*\))?", build)
        if not match or revision not in (None, match[1]):
            raise ValueError("missing or different vkd3d-proton revisions")
        revision = match[1]
        if not report["cases"] or "PAN_G2_GCM_VN" in report:
            raise ValueError("expected ordinary inflight measurements")
        source = None
        for case in report["cases"]:
            abi, adapter, depth = case["abi"], case["adapter"], case.get("inflight")
            if type(depth) is not int or not 1 <= depth <= 4:
                raise ValueError("expected --inflight 1 to 4")
            if source and source != (abi, depth):
                raise ValueError("mixed ABI or queue depth in one report")
            source = abi, depth
            # Windows adapter LUIDs and Linux device UUIDs cannot be compared directly.
            device = dict(adapter=adapter, vkd3d_proton=build)
            if (not re.fullmatch(r"[0-9a-f]{16}(?:[0-9a-f]{16})?", adapter) or
                    not int(adapter, 16) or devices.setdefault(abi, device) != device):
                raise ValueError(f"invalid or inconsistent GPU or build for {abi}")
            key = case["mode"], case["shared"], case["groups"], case["dispatches"]
            if hashes.setdefault(key, case["hash"]) != case["hash"]:
                raise ValueError(f"output hashes differ for {key}")
            row = workloads.setdefault((abi, *key), dict(
                abi=abi, mode=case["mode"], shared=case["shared"], groups=case["groups"],
                dispatches=case["dispatches"], hash=case["hash"], depths=[]))
            if any(x["inflight"] == depth for x in row["depths"]):
                raise ValueError(f"duplicate depth {depth} for {abi} {key}")
            apis = {"vulkan": "dx_minus_vk"}
            if "vulkan-uav" in case:
                apis["vulkan-uav"] = "dx_minus_uav"
            result = dict(inflight=depth, samples_per_run=case["samples_per_run"],
                          warmup=case["warmup"],
                          elapsed_mean_us={api: case[api]["elapsed_mean"] for api in ("d3d12", *apis)})
            for api, label in apis.items():
                result[label] = difference(case, api, label)
            row["depths"].append(result)

    rows = [workloads[key] for key in sorted(workloads)]
    for row in rows:
        row["depths"].sort(key=lambda d: d["inflight"])
    return dict(devices=devices, cases=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reports", type=Path, nargs="+")
    args = parser.parse_args()
    try:
        report = compare(json.loads(p.read_text(encoding="utf-8-sig")) for p in args.reports)
        print(json.dumps(report, indent=2, allow_nan=False))
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
