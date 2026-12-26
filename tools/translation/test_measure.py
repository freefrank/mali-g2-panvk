import contextlib
import io
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from measure import main, panvk_stats, parse, summarize
import record


def probe(api, *, abi="linux-arm64", digest="12345678", gpu=6000):
    return (f"bench api={api} abi={abi} mode=chain groups=2 dispatches=8 samples=2 warmup=3\n"
            "adapter=1234567890abcdef1234567890abcdef\n"
            f"verified words=128 hash={digest}\nprocess_ns=8000\n"
            f"ns 0 1000 2000 7000 {gpu}\nns 1 2000 1000 9000 {gpu}\n")


class MeasureTests(unittest.TestCase):
    def test_split_barrier_scope(self):
        calls = []

        def launch(cmd, *, stdout, **kwargs):
            _, exe, arg, groups, dispatches, _, option = cmd
            self.assertEqual(option, "--shared")
            calls.append(arg)
            mode = arg.removesuffix("-uav")
            api = "d3d12" if Path(exe).name == "dx.exe" else "vulkan"
            if arg == "split-uav":
                self.assertEqual(api, "vulkan")
                api = "vulkan-uav"
            words = int(groups) * 64 * (int(dispatches) if mode == "split" else 1)
            text = probe(api, abi="wine").replace("words=128", f"words={words}")
            text = text.replace("chain groups=2 dispatches=8", f"{mode} groups={groups} dispatches={dispatches}")
            stdout.write(text.replace("warmup=3", "warmup=3 shared=1").encode())

        def invoke(*args):
            with patch("sys.argv", ["measure.py", *map(str, args)]), contextlib.redirect_stdout(io.StringIO()) as out:
                main()
                return json.loads(out.getvalue())

        with tempfile.TemporaryDirectory() as tmp, patch("measure.subprocess.run", side_effect=launch):
            path = Path(tmp) / "split"
            report = invoke("wine", path, "--prefix", "wine", "--samples", 2, "--workload", "shared", "--split-uav")
            self.assertEqual(calls, ["chain"] * 4 + ["split", "split-uav", "split"] * 2)
            self.assertNotIn("vulkan-uav", report["cases"][0])
            self.assertIn("dx_minus_uav_median_us", report["cases"][1])
            self.assertEqual(invoke("read", path), report)
            (path / "shared-split-256-4-uav.txt").unlink()
            with self.assertRaises(FileNotFoundError):
                invoke("read", path)

    @staticmethod
    def panvk_trace():
        prefix = "PANVK_G2_V1 pid=123 tid=234 t=11.123456 "
        rows = [
            "submitstat final interval_ns=200000000 submissions=133 signalling=133 "
            "waits=100 hops=98 evts=0 csfwaits=3 pollhits=0",
            "submitstat per_s=665.0 signalling_per_s=665.0",
            "latstat per_s waits=500 wait_ms=0.43 hops=490 hop_us=18 max_hop_us=32 "
            "evts=0 evt_us=0 max_evt_us=0 csfwaits=15 csfwait_ms=0.98 pollhits=0 inflight_limit=2"]
        return "".join(prefix + line + "\n" for line in rows)

    def test_panvk_stats(self):
        text = self.panvk_trace()
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "probe.trace"
            path.write_text(text)
            stats = panvk_stats(path)
            self.assertEqual(stats["hops"], 98)
            self.assertEqual(stats["hop_us"], 18)
            self.assertIsNone(stats["evt_us"])
            for bad in ("", text + text, text.replace("pid=123", "pid=42", 1),
                        text.replace("waits=500", "waits=100"), text.replace("hop_us=18", "hop_us=nan"),
                        text.replace("interval_ns=200000000", "interval_ns=0"),
                        text.replace("submitstat final", "submitstat"), text.split("latstat")[0]):
                path.write_text(bad)
                with self.assertRaises(ValueError):
                    panvk_stats(path)

    def test_inflight_accounts_for_drain(self):
        def queued(api, depth=3):
            return probe(api, gpu=0).replace("warmup=3", f"warmup=3 inflight={depth}").replace(
                "process_ns=8000", "process_ns=8000 caller_ns=6000 elapsed_ns=25000")

        runs = [parse(queued(api), inflight=3)
                for api in ("vulkan", "d3d12", "d3d12", "vulkan")]
        result = summarize(runs)
        self.assertEqual(result["inflight"], 3)
        self.assertEqual(result["d3d12"]["elapsed_mean"], 12.5)
        self.assertEqual(result["vulkan"]["iteration"], [11, 12])
        self.assertEqual(result["dx_minus_vk_elapsed_mean_us"], 0)
        self.assertIsNone(result["vulkan"]["gpu"])
        with self.assertRaises(ValueError):
            summarize(runs[:3] + [parse(queued("vulkan", 1), inflight=1)])
        for text in (queued("vulkan", 1), queued("vulkan").replace("25000", "21000"),
                     queued("vulkan").replace(" elapsed_ns=25000", ""),
                     queued("vulkan").replace("7000 0", "7000 1")):
            with self.assertRaises(ValueError):
                parse(text, inflight=3)

    def test_verify_wine_backend_across_runs(self):
        marker = b"0123:info:vkd3d-proton:vkd3d_instance_init: vkd3d-proton - build: 16ff748+ (v3.2+).\r\n"

        def launch(cmd, *, stdout, stderr, env, **kwargs):
            _, exe, mode, groups, dispatches, _, _ = cmd
            if env and "PANVK_G2_TRACE_FILE" in env:
                trace = Path(env["PANVK_G2_TRACE_FILE"])
                self.assertEqual(trace, Path(stdout.name).with_suffix(".trace").absolute())
                self.assertEqual(trace.read_bytes(), b"")
                self.assertEqual(env["PANVK_G2_DIAGNOSTICS"], "1")
                trace.write_text(self.panvk_trace())
            dx = Path(exe).name == "dx.exe"
            if dx:
                self.assertEqual(env["VKD3D_DEBUG"], "info")
                stderr.write(marker)
            words = int(groups) * 64 * (int(dispatches) if mode == "split" else 1)
            log = probe("d3d12" if dx else "vulkan", abi="wine")
            log = log.replace("chain groups=2 dispatches=8", f"{mode} groups={groups} dispatches={dispatches}")
            stdout.write(log.replace("words=128", f"words={words}").replace("warmup=3", "warmup=3 shared=1").encode())

        def invoke(*args):
            with patch("sys.argv", ["measure.py", *map(str, args), "--require-vkd3d"]), \
                 contextlib.redirect_stdout(io.StringIO()) as out:
                main()
                return json.loads(out.getvalue())

        with tempfile.TemporaryDirectory() as tmp, patch("measure.subprocess.run", side_effect=launch):
            path = Path(tmp) / "run"
            result = invoke("wine", path, "--prefix", "wine", "--workload", "shared", "--samples", 2)
            self.assertEqual(result["vkd3d_proton"], "16ff748+ (v3.2+)")
            self.assertEqual(invoke("read", path), result)
            self.assertNotIn("panvk_stats", result)
            stats_path = Path(tmp) / "stats"
            stats = invoke("wine", stats_path, "--prefix", "wine", "--workload", "shared",
                           "--samples", 2, "--panvk-stats")
            self.assertEqual(len(stats["panvk_stats"]), 8)
            self.assertEqual(invoke("read", stats_path, "--panvk-stats"), stats)
            self.assertEqual(invoke("read", stats_path), result)
            last = path / "shared-split-256-2-dx.log"
            other = marker.replace(b"16ff748", b"1234567")
            for bad in (b"Wine builtin d3d12", other, marker + other):
                last.write_bytes(bad)
                with self.assertRaisesRegex(ValueError, "vkd3d-proton"):
                    invoke("read", path)

    def test_dx_gcm_ab_runs_and_replay(self):
        calls = []

        def launch(cmd, *, stdout, env, **kwargs):
            exe, mode = Path(cmd[3]).name, cmd[4]
            flag = env["PAN_G2_GCM_VN"]
            calls.append((exe, mode, flag))
            api = "d3d12" if exe == "dx-arm64" else "vulkan"
            if mode == "chain-uav":
                api, mode = "vulkan-uav", "chain"
            words = 256 * 64 * (128 if mode == "split" else 1)
            log = probe(api, gpu=5000 if flag == "36" else 6000)
            log = log.replace("mode=chain groups=2 dispatches=8", f"mode={mode} groups=256 dispatches=128")
            log = log.replace("words=128", f"words={words}").replace("warmup=3", "warmup=3 shared=1")
            stdout.write(log.encode())

        def invoke(*argv):
            with patch("sys.argv", ["measure.py", *map(str, argv)]), contextlib.redirect_stdout(io.StringIO()) as out:
                main()
                return json.loads(out.getvalue())

        with tempfile.TemporaryDirectory() as tmp, patch.dict(os.environ, PAN_G2_GCM_VN="12"):
            root = Path(tmp).resolve()
            for name in ("vk-arm64", "dx-arm64", "driver.so", "libvkd3d-proton-d3d12.so",
                         "libvkd3d-proton-d3d12core.so"):
                (root / name).touch()
            results = root / "run"
            with patch("measure.subprocess.run", side_effect=launch):
                report = invoke("linux-arm64", results, "--bin", root, "--driver", root / "driver.so",
                                "--linuxfs", root, "--samples", 2, "--dx-gcm-ab")
            expected = []
            for mode in ("chain", "split"):
                seq = [("vk-arm64", mode, "4")]
                if mode == "chain":
                    seq.append(("vk-arm64", "chain-uav", "4"))
                seq.extend([("dx-arm64", mode, "4"), ("dx-arm64", mode, "36")])
                expected.extend(seq + seq[::-1])
            self.assertEqual(calls, expected)
            self.assertEqual(os.environ["PAN_G2_GCM_VN"], "12")
            self.assertEqual(invoke("read", results), report)
            for case in report["cases"]:
                self.assertEqual(case["dx36_minus_dx4_median_us"]["gpu"], -1.0)
            path = results / "shared-chain-256-3-dx36.txt"
            path.write_text(path.read_text().replace("hash=12345678", "hash=deadbeef"))
            with self.assertRaisesRegex(ValueError, "hashes differ"):
                invoke("read", results)

    def test_record_only_is_not_a_timing_run(self):
        header = ("record-only api=d3d12 abi=linux-arm64 mode=chain groups=1 "
                  "dispatches=128 samples=1 warmup=3\nadapter=" + "a" * 32 +
                  "\nrecorded batches=4 dispatches=512\n")
        with self.assertRaises(ValueError):
            parse(header)
        prefix = "PANVK_G2_V1 pid=1 tid=1 t=0.0 "
        dispatch = prefix + "dispatch 1x1x1 sh=12345678 wg=64x1x1 glob=1 tls=0 wls=0\n"
        barrier = prefix + "barrier " + record.WIDE + "\n"
        events = (dispatch + barrier) * 512
        record.summarize(header, events, "d3d12", "chain")
        tile = header.replace("warmup=3", "warmup=3 shared=1")
        shared = events.replace("wls=0", "wls=2304")
        record.summarize(tile, shared, "d3d12", "chain", True)
        large = tile.replace("groups=1 ", "groups=256 ")
        trace256 = shared.replace("dispatch 1x1x1", "dispatch 256x1x1")
        _, traced = record.summarize(large, trace256, "d3d12", "chain", True, 256)
        self.assertNotIn("wls_wait", traced)
        waits = (prefix + "wls_wait bytes=113246208\n") * 2
        _, traced = record.summarize(large, trace256 + waits, "d3d12", "chain", True, 256)
        self.assertEqual(traced["wls_wait"], {"bytes=113246208": 2})
        for log, trace in ((large, shared), (tile, trace256)):
            with self.assertRaises(ValueError):
                record.summarize(log, trace, "d3d12", "chain", True, 256)
        for log, trace, flag in ((tile, events, True), (header, shared, False),
                                 (header, shared, True)):
            with self.assertRaises(ValueError):
                record.summarize(log, trace, "d3d12", "chain", flag)
        for bad in (events[:-len(barrier)], events[len(dispatch):],
                    events.replace(record.WIDE, record.NARROW)):
            with self.assertRaises(ValueError):
                record.summarize(header, bad, "d3d12", "chain")

    def test_shared_pair_requires_matching_workloads(self):
        def tile(api):
            return parse(probe(api).replace("warmup=3", "warmup=3 shared=1"))

        vk, dx = tile("vulkan"), tile("d3d12")
        self.assertTrue(summarize([vk, dx, dx, vk])["shared"])
        with self.assertRaises(ValueError):
            summarize([vk, dx, parse(probe("d3d12")), vk])

    def test_wide_barrier_control(self):
        vk = parse(probe("vulkan"))
        wide = parse(probe("vulkan-uav", gpu=9000))
        dx = parse(probe("d3d12", gpu=8000))
        result = summarize([vk, wide, dx, dx, wide, vk])
        self.assertEqual(result["uav_minus_vk_median_us"]["gpu"], 3)
        self.assertEqual(result["dx_minus_uav_median_us"]["gpu"], -1)

    def test_paired_time_and_unavailable_clock(self):
        vk = parse(probe("vulkan", gpu=0))
        dx = parse(probe("d3d12"))
        result = summarize([vk, dx, dx, vk])
        self.assertEqual(result["d3d12"]["batch"], [11.0, 12.0])
        self.assertEqual(result["d3d12"]["process_mean"], 4.0)
        self.assertEqual(result["d3d12"]["gpu"], [6.0, 6.0])
        self.assertIsNone(result["dx_minus_vk_median_us"]["gpu"])
        self.assertIsNone(result["dx_minus_vk_caller_mean_us"])
        self.assertIsNone(result["vulkan"]["other_threads_mean"])

    def test_thread_cpu_split(self):
        def timed(api, process, caller):
            return parse(probe(api).replace("process_ns=8000",
                                            f"process_ns={process} caller_ns={caller}"))
        vk = timed("vulkan", 8000, 8000)
        dx = timed("d3d12", 13000, 7000)
        dx2 = timed("d3d12", 15000, 5000)
        report = summarize([vk, dx, dx2, vk])
        self.assertEqual(report["vulkan"]["other_threads_mean"], 0)
        self.assertEqual(report["dx_minus_vk_process_mean_us"], 3)
        self.assertEqual(report["dx_minus_vk_caller_mean_us"], -1)
        self.assertEqual(report["dx_minus_vk_other_threads_mean_us"], 4)
        for invalid in (timed("d3d12", 8000, 9000), timed("d3d12", 8000, 0),
                        timed("d3d12", 0, 7000), parse(probe("d3d12"))):
            report = summarize([vk, dx, invalid, vk])
            self.assertIsNone(report["d3d12"]["other_threads_mean"])
            self.assertIsNone(report["dx_minus_vk_other_threads_mean_us"])

    def test_reject_incomparable_runs(self):
        vk = parse(probe("vulkan"))
        dx = parse(probe("d3d12"))
        for other in (vk, parse(probe("d3d12", abi="wine")),
                      parse(probe("d3d12").replace("adapter=1", "adapter=2")),
                      parse(probe("d3d12", digest="87654321"))):
            with self.assertRaises(ValueError):
                summarize([vk, dx, other, vk])

    def test_sweep_deltas_and_cpu_time(self):
        vk = parse(probe("vulkan"))
        wide = parse(probe("vulkan-uav").replace("process_ns=8000", "process_ns=0"))
        dx = probe("d3d12", gpu=0).replace("process_ns=8000", "process_ns=12000")
        first = parse(dx.replace("7000 0", "11000 0"))
        second = parse(dx.replace("9000 0", "3000 0"))
        report = summarize([vk, wide, first, second, wide, vk])
        self.assertEqual(report["vulkan"]["record_submit"], [3.0, 3.0])
        self.assertEqual(report["dx_minus_vk_run_batch_medians_us"], [2.0, -3.0])
        self.assertEqual(report["dx_minus_vk_p95_us"]["batch"], 2.0)
        self.assertEqual(report["dx_minus_vk_process_mean_us"], 2.0)
        self.assertIsNone(report["dx_minus_uav_process_mean_us"])
        self.assertIsNone(report["uav_minus_vk_process_mean_us"])
        self.assertIsNone(report["dx_minus_uav_p95_us"]["gpu"])

    def test_reject_partial_output(self):
        log = probe("d3d12")
        for bad in (log.split("ns 1")[0], log.replace("ns 1 ", "ns 0 "),
                    log.replace("words=128", "words=16"), log.replace("verified", "failed")):
            with self.assertRaises(ValueError):
                parse(bad)


if __name__ == "__main__":
    unittest.main()
