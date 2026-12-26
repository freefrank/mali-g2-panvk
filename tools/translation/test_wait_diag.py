import contextlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import wait_diag


STDOUT = (
    "bench api=d3d12 abi=wine mode=split groups=1 dispatches=128 samples=2 warmup=3\n"
    "adapter=1234567890abcdef\nverified words=8192 hash=12345678\n"
    "process_ns=10000000 caller_ns=0\n"
    "ns 0 1000 2000 7000 6000\nns 1 1500 3000 9000 8000\n")
LOG = (
    "vkd3d-proton: unrelated logging\n"
    "dx_wait_diag v=1 mode=split groups=1 dispatches=128 samples=2 warmup=3 shared=0 "
    "fast_iterations=4096 fast_warmup=16\n"
    "dx_wait_diag sample=0 execute_enqueue_ns=1250 signal_enqueue_ns=750 null_wait_ns=7000\n"
    "dx_wait_diag sample=1 execute_enqueue_ns=1800 signal_enqueue_ns=1200 null_wait_ns=9000\n"
    "dx_wait_diag fast_iterations=4096 fast_elapsed_ns=409600\n")

V2_ROWS = [
    (1250, 750, 0, 0, 0, 0),
    (1800, 1200, 0, 0, 0, 0),
    (1300, 700, 6500, 500, 5, 4),
    (1600, 400, 2000, 1000, 6, 7),
    (1000, 1000, 3750, 250, 7, 7),
    (1700, 1300, 8500, 500, 10, 8),
]


def queued_probe(rows=V2_ROWS, *, inflight=3, warmup=3, shared=False):
    stdout = (f"bench api=d3d12 abi=wine mode=split groups=1 dispatches=128 "
              f"samples={len(rows)} warmup={warmup}" + (" shared=1" if shared else "") +
              f" inflight={inflight}\nadapter=1234567890abcdef\n"
              "verified words=8192 hash=12345678\n"
              "process_ns=10000000 caller_ns=0 elapsed_ns=1000000\n")
    log = (f"dx_wait_diag v=2 mode=split groups=1 dispatches=128 samples={len(rows)} "
           f"warmup={warmup} shared={int(shared)} fast_iterations=4096 fast_warmup=16 "
           f"inflight={inflight}\n")
    for i, (execute, signal, wait, query, target, completed) in enumerate(rows):
        stdout += f"ns {i} 1000 {execute + signal} {wait + query} 0\n"
        log += (f"dx_wait_diag sample={i} execute_enqueue_ns={execute} "
                f"signal_enqueue_ns={signal} null_wait_ns={wait} query_ns={query} "
                f"target={target} completed={completed}\n")
    log += "dx_wait_diag fast_iterations=4096 fast_elapsed_ns=409600\n"
    return log, stdout


class WaitDiagnosticTests(unittest.TestCase):
    def test_parse_and_summary(self):
        run = wait_diag.parse(LOG.replace("\n", "\r\n"), STDOUT)
        self.assertEqual(run["rows"], [(1250, 750, 7000), (1800, 1200, 9000)])
        result = wait_diag.summarize(run)
        self.assertEqual(result["execute_enqueue"], dict(median_us=1.525, p95_us=1.8, mean_us=1.525))
        self.assertEqual(result["null_wait"]["median_us"], 8.0)
        self.assertEqual(result["completed_null_mean_us"], 0.1)
        self.assertEqual(result["fast_warmup"], 16)
        self.assertEqual(set(result), {
            "abi", "mode", "groups", "dispatches", "samples", "warmup", "shared",
            "hash", "adapter", "fast_iterations", "fast_warmup", "fast_elapsed_ns",
            "execute_enqueue", "signal_enqueue", "null_wait", "completed_null_mean_us"})

    def test_v2_parse_and_grouped_summary(self):
        log, stdout = queued_probe(shared=True)
        run = wait_diag.parse(log.replace("\n", "\r\n"), stdout)
        self.assertEqual(run["rows"], V2_ROWS)
        self.assertTrue(run["shared"])
        self.assertEqual((run["version"], run["inflight"]), (2, 3))
        result = wait_diag.summarize(run)
        self.assertEqual(result["query"], dict(median_us=0.375, p95_us=1.0, mean_us=0.375))
        self.assertEqual(result["wait"]["median_us"], 3.5)
        groups = result["wait_groups"]
        self.assertEqual({name: group["count"] for name, group in groups.items()},
                         dict(ready=2, pending=1, no_wait=2))
        self.assertEqual(groups["ready"]["null_wait"],
                         dict(median_us=2.875, p95_us=3.75, mean_us=2.875))
        self.assertEqual(groups["ready"]["wait"]["median_us"], 3.5)
        self.assertEqual(groups["pending"]["query"]["median_us"], 0.5)
        self.assertEqual(groups["no_wait"]["null_wait"]["p95_us"], 0)
        self.assertEqual(groups["no_wait"]["execute_enqueue"]["median_us"], 1.525)
        final = result["final_drain"]
        self.assertEqual((final["count"], final["status"], final["target"], final["completed"]),
                         (1, "pending", 10, 8))
        self.assertEqual(final["null_wait"]["median_us"], 8.5)
        self.assertEqual(final["wait"]["median_us"], 9)
        self.assertEqual(result["completed_null_mean_us"], 0.1)

    def test_v2_queue_schedule_and_short_final_drain(self):
        cases = [
            (1, [(1000, 1000, 10, 2, 5, 4), (1000, 1000, 20, 2, 6, 5)]),
            (2, [(1000, 1000, 0, 0, 0, 0), (1000, 1000, 10, 2, 5, 4),
                 (1000, 1000, 20, 2, 7, 7)]),
            (4, [(1000, 1000, 0, 0, 0, 0)] * 3 +
                [(1000, 1000, 10, 2, 5, 4), (1000, 1000, 20, 2, 9, 5)]),
            (4, [(1000, 1000, 0, 0, 0, 0), (1000, 1000, 10, 2, 6, 4)]),
            (4, [(1000, 1000, 10, 2, 5, 5)]),
        ]
        for depth, rows in cases:
            with self.subTest(depth=depth, samples=len(rows)):
                run = wait_diag.parse(*queued_probe(rows, inflight=depth))
                self.assertEqual(run["rows"], rows)
                result = wait_diag.summarize(run)
                self.assertEqual(sum(group["count"] for group in result["wait_groups"].values()) +
                                 result["final_drain"]["count"], len(rows))
        single = wait_diag.summarize(wait_diag.parse(*queued_probe(cases[-1][1], inflight=4)))
        self.assertEqual(single["final_drain"]["status"], "ready")
        self.assertEqual(single["wait_groups"]["ready"]["count"], 0)
        self.assertEqual(single["wait_groups"]["ready"]["null_wait"],
                         dict(median_us=None, p95_us=None, mean_us=None))

    def test_v2_zero_warmup(self):
        rows = [(1000, 1000, 10, 2, 2, 1), (1000, 1000, 20, 2, 3, 2)]
        self.assertEqual(wait_diag.parse(*queued_probe(rows, inflight=1, warmup=0))["rows"], rows)

    def test_v2_requires_matching_header_and_stdout_depth(self):
        log, stdout = queued_probe()
        cases = [
            (log.replace(" inflight=3", ""), stdout),
            (log.replace(" inflight=3", " inflight=0"), stdout),
            (log.replace(" inflight=3", " inflight=5"), stdout),
            (log.replace(" inflight=3", " inflight=33"), stdout),
            (log.replace("v=2", "v=1"), stdout),
            (log.replace("v=2", "v=3"), stdout),
            (log, stdout.replace(" inflight=3", "")),
            (log, stdout.replace(" inflight=3", " inflight=2")),
            (log, stdout.replace(" elapsed_ns=1000000", "")),
            (log, stdout.replace("elapsed_ns=1000000", "elapsed_ns=1")),
            (log, stdout.replace("7000 0", "7000 1")),
            (log.replace("shared=0", "shared=1"), stdout),
        ]
        for bad_log, bad_stdout in cases:
            with self.subTest(log=bad_log, stdout=bad_stdout), self.assertRaises(ValueError):
                wait_diag.parse(bad_log, bad_stdout)

    def test_v2_rejects_missing_reordered_and_extra_fields(self):
        log, stdout = queued_probe()
        cases = [
            log.replace(" query_ns=0 target=0 completed=0", "", 1),
            log.replace("query_ns=0 target=0", "target=0 query_ns=0", 1),
            log.replace("sample=1 ", "sample=0 ", 1),
            log.replace("completed=0", "completed=0 extra=0", 1),
            log.rsplit("dx_wait_diag fast_", 1)[0],
            log + log,
            log.replace("fast_elapsed_ns=409600", "fast_elapsed_ns=0"),
        ]
        for bad in cases:
            with self.subTest(log=bad), self.assertRaises(ValueError):
                wait_diag.parse(bad, stdout)

    def test_v2_validates_timing_partition(self):
        log, stdout = queued_probe()
        for old, new in (("execute_enqueue_ns=1300", "execute_enqueue_ns=1301"),
                         ("signal_enqueue_ns=700", "signal_enqueue_ns=701"),
                         ("null_wait_ns=6500", "null_wait_ns=7000"),
                         ("query_ns=500", "query_ns=501")):
            with self.subTest(field=old), self.assertRaisesRegex(ValueError, "timing"):
                wait_diag.parse(log.replace(old, new, 1), stdout)

    def test_v2_rejects_invalid_targets_and_completed_values(self):
        # Sample 3 queries after sample 2 has waited for target 5; a value of 4
        # stays monotone but cannot satisfy that previous completed wait.
        cases = [
            (0, 4, 5), (2, 4, 4), (5, 4, 8),
            (2, 5, 3), (2, 5, 8), (2, 5, 18446744073709551615),
            (3, 5, 4), (4, 5, 6),
        ]
        for sample, field, value in cases:
            rows = list(V2_ROWS)
            changed = list(rows[sample])
            changed[field] = value
            rows[sample] = tuple(changed)
            with self.subTest(sample=sample, field=field, value=value), self.assertRaisesRegex(
                    ValueError, "target|completed"):
                wait_diag.parse(*queued_probe(rows))

    def test_v2_no_wait_requires_zero_query_wait_and_completion(self):
        for field in (2, 3, 5):
            rows = list(V2_ROWS)
            changed = list(rows[0])
            changed[field] = 1
            rows[0] = tuple(changed)
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, "no-wait"):
                wait_diag.parse(*queued_probe(rows))

    def test_reject_missing_partial_or_duplicate(self):
        for log in ("", LOG.rsplit("dx_wait_diag fast_", 1)[0], LOG + LOG,
                    LOG.replace("sample=1", "sample=2"),
                    LOG.replace("v=1", "v=2"),
                    LOG.replace("fast_elapsed_ns=409600", "fast_elapsed_ns=0"),
                    LOG.replace("fast_iterations=4096 fast_elapsed", "fast_iterations=1 fast_elapsed")):
            with self.subTest(log=log), self.assertRaises(ValueError):
                wait_diag.parse(log, STDOUT)

    def test_reject_workload_and_timing_mismatch(self):
        for change in ("groups=2", "samples=3", "shared=1", "mode=chain"):
            old = change.split("=")[0] + "="
            import re
            log = re.sub(old + r"\w+", change, LOG, count=1)
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "workload"):
                wait_diag.parse(log, STDOUT)
        for old, new in (("execute_enqueue_ns=1250", "execute_enqueue_ns=1251"),
                         ("null_wait_ns=7000", "null_wait_ns=7001")):
            with self.assertRaisesRegex(ValueError, "timing"):
                wait_diag.parse(LOG.replace(old, new), STDOUT)
        with self.assertRaisesRegex(ValueError, "D3D12"):
            wait_diag.parse(LOG, STDOUT.replace("api=d3d12", "api=vulkan"))

    def test_directory_replay_and_missing_diagnostic(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "split-1-0-vk.txt").write_text(STDOUT.replace("api=d3d12", "api=vulkan"))
            (root / "split-1-0-vk.log").write_text("normal Vulkan log\n")
            for i in (1, 2):
                (root / f"split-1-{i}-dx.txt").write_text(STDOUT)
                (root / f"split-1-{i}-dx.log").write_text(LOG)
            def invoke():
                with patch("sys.argv", ["wait_diag.py", str(root)]), contextlib.redirect_stdout(io.StringIO()) as out:
                    wait_diag.main()
                    return json.loads(out.getvalue())
            result = invoke()
            self.assertEqual(len(result["runs"]), 2)
            self.assertEqual(result["runs"][0]["log"], (root / "split-1-1-dx.log").as_posix())
            self.assertEqual(result["runs"][0]["completed_null_mean_us"], 0.1)
            for suffix, contents in [("txt", STDOUT), ("log", LOG)]:
                path = root / f"split-1-2-dx.{suffix}"
                path.unlink()
                with self.assertRaisesRegex(ValueError, "incomplete D3D12 probe pair"):
                    invoke()
                path.write_text(contents)
            (root / "split-1-2-dx.log").write_text("no diagnostic\n")
            with self.assertRaisesRegex(ValueError, "split-1-2-dx.log"):
                invoke()

    def test_directory_replays_v1_and_v2_with_unconventional_names(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            log, stdout = queued_probe()
            for name, output, diagnostic in (("legacy", STDOUT, LOG), ("queued", stdout, log),
                                              ("vulkan", stdout.replace("api=d3d12", "api=vulkan"), "")):
                (root / f"{name}.txt").write_text(output)
                (root / f"{name}.log").write_text(diagnostic)
            with patch("sys.argv", ["wait_diag.py", str(root)]), \
                 contextlib.redirect_stdout(io.StringIO()) as out:
                wait_diag.main()
                result = json.loads(out.getvalue())
            self.assertEqual((result["schema"], result["units"]), (1, "microseconds"))
            self.assertEqual(len(result["runs"]), 2)
            self.assertNotIn("version", result["runs"][0])
            self.assertEqual(result["runs"][1]["wait_groups"]["no_wait"]["count"], 2)
            self.assertEqual(result["runs"][1]["final_drain"]["status"], "pending")


if __name__ == "__main__":
    unittest.main()
