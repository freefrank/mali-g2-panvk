import io
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

from fsrun_summary import COUNTERS, RECORD, summarize, window_clocks


def sample(t, active):
    data = [t, t + 10] + [0] * 512
    data[34] = active
    return RECORD.pack(*data)


def log(label, start, end, digest="abc", us=10):
    return (f"{label} FSRUN_WINDOW start_ns={start} end_ns={end}\n"
            f"FSRUN_RESULT rt=0 frames=2 passes=3 frame_us={us} hash={digest}\n")


class FsrunSummaryTest(unittest.TestCase):
    def test_compute_tasks_and_cycles_use_observed_work(self):
        lines, rows = [], []
        for i, (mode, jobs, tasks, warps, cycles) in enumerate([
                ("ref", 4, 128, 256, 1024), ("new", 3, 48, 192, 576),
                ("new", 0, 1, 0, 30), ("ref", 1, 32, 16, 64)]):
            t = i * 10
            lines.extend(log(mode, t, t + 10).splitlines())
            row = [t, t + 10] + [0] * 512
            row[34], row[35], row[36], row[410] = cycles, jobs, tasks, warps
            rows.append(RECORD.pack(*row))
        for detail in (True, False):
            result = summarize(lines, io.BytesIO(b"".join(rows)), paired_baseline="ref",
                               metrics=True, window_totals=detail)
            metrics = result["paired_metrics"][0]["metrics"]
            self.assertEqual(metrics["tasks_per_job"]["pairs"], 1)
            self.assertEqual(metrics["tasks_per_job"]["median_pct"], -50)
            self.assertEqual(metrics["compute_cycles_per_warp"]["pairs"], 1)
            self.assertEqual(metrics["compute_cycles_per_warp"]["median_pct"], -25)
            self.assertEqual(metrics["ITER_COMP_TASK_COMPLETED"]["pairs"], 2)

    def test_held_clocks_clip_intervals_and_require_coverage(self):
        rows = [[t, t + 1, 5, 9, t] for t in [0, 2, 6, 8, 14]]
        run = dict(start=1, end=11)
        self.assertEqual(window_clocks(rows)(run), [5.4, 5, 9])
        self.assertIsNone(window_clocks(rows)(dict(start=1, end=15)))
        self.assertIsNone(window_clocks(rows)(dict(start=2, end=11)))
        with self.assertRaises(ValueError):
            window_clocks(rows + rows)
        for field, value in [(1, 0), (4, 2_800_001)]:
            readings = [[t, 1, 1, 1, t] for t in range(0, 5_000_000, 1_000_000)]
            readings[2][field] = value
            self.assertIsNone(window_clocks(readings)(dict(start=0, end=4_000_000)))

    def test_clock_filter_preserves_pairs_and_complete_summary(self):
        lines, rows, clocks = [], [], []
        for i, mode in enumerate(("ref", "opt", "opt", "ref", "ref", "opt")):
            t = i * 10
            lines.extend(log(mode, t, t+10, us=12 if i == 1 else 10).splitlines())
            rows.append(sample(t, 10))
            ddr = {1: 95, 2: 94}.get(i, 100)
            clocks.extend([x, 100, 100, ddr, x] for x in range(t, t+10, 2))
        report = summarize(lines, io.BytesIO(b"".join(rows)), paired_baseline="ref",
                           metrics=True, clocks=clocks)["paired_metrics"][0]
        self.assertEqual(report["pairs"], 3)
        self.assertEqual(report["metrics"]["submit_us"]["median_pct"], 0)
        subset = report["clock_matched"]
        self.assertEqual((subset["pairs"], subset["incomplete"], subset["outside_band"]), (1, 1, 1))
        self.assertEqual(subset["metrics"]["submit_us"]["median_pct"], 20)
        self.assertEqual(report["clock_steady"], dict(pairs=0, metrics={}))

    def test_steady_clocks_reject_equal_averages_with_transitions(self):
        lines, rows, clocks = [], [], []
        for i, mode in enumerate(("ref", "opt", "opt", "ref")):
            t = i * 10
            lines.extend(log(mode, t, t+10, us=8 if i == 2 else 10).splitlines())
            rows.append(sample(t, 10))
            for j, x in enumerate(range(t, t+10, 2)):
                core = (90, 110, 100, 100, 100)[j] if not i else 100
                clocks.append([x, core, 100, 100, x])
        clocks.append([40, 100, 100, 100, 40])
        report = summarize(lines, io.BytesIO(b"".join(rows)), paired_baseline="ref",
                           metrics=True, clocks=clocks)["paired_metrics"][0]
        self.assertEqual(report["clock_matched"]["pairs"], 2)
        steady = report["clock_steady"]
        self.assertEqual(steady["pairs"], 1)
        self.assertEqual(steady["metrics"]["submit_us"]["by_first"], {"opt": -20})

    def test_graphics_traffic_and_normalized_pairs(self):
        rows, lines = [], []
        for i, (mode, wait, warps, triangles) in enumerate([
                ("ref", 40, 8, 10), ("alt", 30, 3, 5),
                ("alt", 0, 0, 10), ("ref", 10, 2, 0)]):
            row = [10 * i, 10 * (i + 1)] + [0] * 512
            row[194], row[151], row[134], row[136] = wait, warps, 60, triangles
            row[447], row[305], row[492] = 72, 90 if mode == "ref" else 45, 36
            rows.append(RECORD.pack(*row))
            lines.extend(log(mode, *row[:2]).replace("rt=0", "rt=1").splitlines())
        for detail in (False, True):
            result = summarize(lines, io.BytesIO(b"".join(rows)), graphics=True,
                               paired_baseline="ref", metrics=True, window_totals=detail)
            metrics = result["paired_metrics"][0]["metrics"]
            for name in ("position_wait_per_warp", "tiler_cycles_per_triangle"):
                self.assertEqual(metrics[name], dict(pairs=1, lower=0, median_pct=100,
                                                     by_first={"ref": 100}))
            self.assertEqual(metrics["L2_EXT_WRITE_BEATS"]["median_pct"], -50)
            counts = result["medians"][0]["per_pass"]
            self.assertEqual((counts["BEATS_WR_LSC"], counts["DVS_WARPS"]), (12, 6))

    def test_graphics_counters_and_stage_check(self):
        lines = log("vertex 0", 0, 10).replace("rt=0", "rt=1").splitlines()
        row = [0, 10] + [0] * 512
        row[136], row[194] = 60, 42
        raw = RECORD.pack(*row)
        with self.assertRaises(ValueError):
            summarize(lines, io.BytesIO(raw))
        result = summarize(lines, io.BytesIO(raw), graphics=True)
        counts = result["medians"][0]["per_pass"]
        self.assertEqual(counts["TRIANGLES"], 10)
        self.assertEqual(counts["PRIMASSY_POS_SHADER_WAIT"], 7)
        with self.assertRaises(ValueError):
            summarize(log("compute 0", 0, 10).splitlines(), io.BytesIO(raw), graphics=True)

    def test_multiple_targets_imply_graphics(self):
        data = sample(0, 60) + sample(10, 42)
        text = log("ref", 0, 10) + log("alt", 10, 20)
        for targets in (1, 2, 8):
            lines = text.replace("rt=0", f"rt={targets}").splitlines()
            for graphics in (False, True):
                with self.subTest(targets=targets, graphics=graphics):
                    result = summarize(lines, io.BytesIO(data), graphics=graphics, targets=targets,
                                       paired_baseline="ref", metrics=True)
                    counts = {r["mode"]: r["per_pass"]["ITER_COMP_ACTIVE"] for r in result["medians"]}
                    self.assertEqual(counts, {"ref": 10, "alt": 7})
                    self.assertNotIn("no_fragment_pairs", result["paired_metrics"][0])

    def test_mixed_targets_are_fixed_per_case(self):
        data = sample(0, 1) + sample(10, 1)
        first = log("main@1 ref", 0, 10).replace("rt=0", "rt=6")

        def run(case, count, skip=0):
            second = log(f"{case} alt", 10, 20).replace("rt=0", f"rt={count}")
            return summarize((first + second).splitlines(), io.BytesIO(data),
                             targets="mixed", skip=skip)

        self.assertIn("per_pass", run("post", 1)["medians"][0])
        for case, count in (("main@1", 3), ("main@2", 8), ("post", 0), ("post", 9)):
            with self.subTest(case=case, count=count), self.assertRaises(ValueError):
                run(case, count, skip=1)

    def test_exact_target_count_including_warmup(self):
        data = sample(0, 1) + sample(10, 1)
        first = log("ref", 0, 10).replace("rt=0", "rt=2")
        for graphics in (False, True):
            with self.assertRaises(ValueError):
                summarize(first.splitlines(), io.BytesIO(data), graphics=graphics)
        for count in (0, 1, 3, 8):
            second = log("alt", 10, 20).replace("rt=0", f"rt={count}")
            with self.subTest(count=count), self.assertRaisesRegex(ValueError, "rt=2"):
                summarize((first + second).splitlines(), io.BytesIO(data), targets=2)
        warmup = log("ref", 0, 10)
        measured = log("alt", 10, 20).replace("rt=0", "rt=2")
        with self.assertRaisesRegex(ValueError, "rt=2"):
            summarize((warmup + measured).splitlines(), io.BytesIO(data), targets=2, skip=1)

    def test_invalid_target_count(self):
        for count in (-1, 0, 9):
            lines = log("ref", 0, 10).replace("rt=0", f"rt={count}").splitlines()
            with self.subTest(count=count), self.assertRaisesRegex(ValueError, "--targets"):
                summarize(lines, io.BytesIO(sample(0, 1)), targets=count)

    def test_counter_indices_match_g2_layout(self):
        path = Path(__file__).resolve().parents[1] / "references/libGPUCounters-2.5.0/Mali G2.xml"
        if not path.is_file():
            self.skipTest("optional libGPUCounters reference is not installed")
        blocks = ["GPU Front-end", "Tiler", "Memory System", "Shader Core"]
        indices = {}
        for block in ET.parse(path).findall("CounterBlock"):
            if block.get("type") in blocks:
                base = 2 + 128 * blocks.index(block.get("type"))
                for counter in block.findall("Counter"):
                    indices[counter.get("name")] = base + int(counter.get("index"))
        for name, index in COUNTERS.items():
            with self.subTest(name=name):
                self.assertEqual(index, indices[name])

    def test_shader_counters_are_per_dispatch(self):
        row = [0, 10] + [0] * 512
        row[413], row[414], row[418], row[502] = 12, 30, 9, 18
        result = summarize(log("gi 0", 0, 10).splitlines(), io.BytesIO(RECORD.pack(*row)))
        counts = result["medians"][0]["per_dispatch"]
        self.assertEqual(counts["EXEC_INSTR_FMA"], 2)
        self.assertEqual(counts["EXEC_INSTR_CVT"], 5)
        self.assertEqual(counts["EXEC_STARVE_ICACHE"], 1.5)
        self.assertEqual(counts["EXEC_MSG_STALLED_LSC"], 3)

    def test_warmup_midpoints_and_per_dispatch_median(self):
        lines = (log("warm 0", 0, 5) + log("blur 0", 15, 35) +
                 log("blur 0", 36, 53, us=14) + log("gi 0", 53, 60, "def"))
        stream = io.BytesIO(b"".join(sample(t, t * 6) for t in range(10, 60, 10)))
        result = summarize(lines.splitlines(), stream, skip=1)
        blur, gi = result["medians"]
        self.assertEqual(result["samples"], 5)
        self.assertEqual(blur["runs"], 2)
        self.assertEqual(blur["submit_us"], 12)
        self.assertEqual(blur["per_dispatch"]["ITER_COMP_ACTIVE"], 30)
        self.assertEqual(gi["hash"], "def")
        self.assertEqual(gi["per_dispatch"]["ITER_COMP_ACTIVE"], 50)

    def test_incomplete_counters(self):
        for data in [b"", sample(0, 1), sample(10, 1), sample(0, 1) + sample(20, 1),
                     sample(0, 1) + sample(10, 1) + b"x"]:
            with self.subTest(size=len(data)), self.assertRaises(ValueError):
                summarize(log("0", 0, 20).splitlines(), io.BytesIO(data))

    def test_window_totals_preserve_all_blocks_and_original_summary(self):
        lines = (log("warm 0", 0, 10) + log("gi 0", 10, 30) + log("gi 1", 40, 50))
        data = b"".join(RECORD.pack(t, t + 10, *(t + i for i in range(512)))
                        for t in range(0, 50, 10))
        args = dict(skip=1, paired_baseline="0")
        compact = summarize(lines.splitlines(), io.BytesIO(data), window_totals=True, **args)
        a, b = compact.pop("windows")
        self.assertEqual(compact, summarize(lines.splitlines(), io.BytesIO(data), **args))
        self.assertEqual((a["samples"], b["samples"]), (2, 1))
        self.assertEqual(a["counters"], [30 + 2 * i for i in range(512)])
        self.assertEqual(b["counters"], list(range(40, 552)))
        self.assertEqual(a["totals"]["ITER_COMP_ACTIVE"], 94)

    def test_interleaved_pairs_with_reversal_and_short_tail(self):
        lines = (log("a 0", 0, 10) + log("b 0", 10, 20) +
                 log("a 1", 20, 30, us=15) + log("b 2", 30, 40, us=8) +
                 log("a 1", 40, 50, us=6) + log("b 2", 50, 60, us=90) +
                 log("a 0", 60, 70) + log("b 0", 70, 90)).splitlines()
        data = b"".join(sample(t, 6) for t in range(0, 80, 10))
        with self.assertRaisesRegex(ValueError, "ended too early"):
            summarize(lines, io.BytesIO(data))
        result = summarize(lines, io.BytesIO(data), paired_baseline="0")
        a, b = result["pairs"]
        self.assertEqual(a["delta_us"], [5, -4])
        self.assertEqual(a["median_delta_us"], 0.5)
        self.assertEqual(a["median_gap_us"], 0.01)
        self.assertEqual(a["by_first"], {"0": {"pairs": 1, "median_delta_us": 5},
                                         "1": {"pairs": 1, "median_delta_us": -4}})
        self.assertEqual(b["by_first"], {"0": {"pairs": 1, "median_delta_us": -2}})
        self.assertEqual(b["variant"], "2")
        self.assertEqual(b["delta_us"], [-2])
        self.assertEqual(b["dropped_pairs"], 1)
        self.assertEqual([r["runs"] for r in result["medians"]], [2, 2, 1, 1])
        self.assertEqual(result["medians"][-1]["submit_us"], 8)
        detailed = summarize(lines, io.BytesIO(data), paired_baseline="0", window_totals=True)
        self.assertEqual([r["start"] for r in detailed.pop("windows")], [0, 10, 20, 30, 40, 60])
        self.assertEqual(detailed, result)

    def test_metrics_pool_sessions_by_pair_not_by_run(self):
        lines = (log("x@1 ref", 0, 10, us=100) + log("x@1 alt", 10, 20, us=80) +
                 log("x@2 alt", 20, 30, us=30) + log("x@2 ref", 30, 40, us=20) +
                 log("x@2 ref", 40, 50, us=4) + log("x@2 alt", 50, 60, us=1) +
                 log("x@2 ref", 60, 70) + log("x@2 alt", 70, 90)).splitlines()
        data = b"".join(sample(i * 10, value) for i, value in enumerate([30, 15, 12, 6, 0, 6, 6, 1]))
        for detail in (False, True):
            result = summarize(lines, io.BytesIO(data), paired_baseline="ref", metrics=True,
                               window_totals=detail)
            row, = result["paired_metrics"]
            self.assertEqual((row["case"], row["variant"], row["pairs"]), ("x", "alt", 3))
            self.assertEqual(row["metrics"]["submit_us"],
                             dict(pairs=3, lower=2, median_pct=-20, by_first={"ref": -47.5, "alt": 50}))
            self.assertEqual(row["metrics"]["ITER_COMP_ACTIVE"],
                             dict(pairs=2, lower=1, median_pct=25, by_first={"ref": -50, "alt": 100}))
            self.assertNotIn("GPU_ACTIVE", row["metrics"])
            self.assertEqual(result["pairs"][1]["dropped_pairs"], 1)

    def test_empty_session_requires_opt_in_and_reports_all_dropped_pairs(self):
        text = (log("x@1 ref", 0, 10, us=100) + log("x@1 alt", 10, 20, us=80) +
                log("x@2 alt", 20, 30) + log("x@2 ref", 30, 40) +
                log("x@2 ref", 40, 50) + log("x@2 alt", 50, 60))
        data = sample(0, 6) + sample(10, 3) + sample(20, 12)
        with self.assertRaisesRegex(ValueError, "No complete counter pairs for x@2"):
            summarize(text.splitlines(), io.BytesIO(data), paired_baseline="ref")
        for detail in (False, True):
            result = summarize(text.splitlines(), io.BytesIO(data), paired_baseline="ref",
                               metrics=True, window_totals=detail, allow_empty_sessions=True)
            complete, dropped = result["pairs"]
            self.assertEqual(complete["delta_us"], [-20])
            self.assertEqual(dropped["case"], "x@2")
            self.assertEqual(dropped["dropped_pairs"], 2)
            self.assertEqual(dropped["delta_us"], [])
            self.assertIsNone(dropped["median_delta_us"])
            self.assertIsNone(dropped["median_gap_us"])
            self.assertEqual(result["dropped_sessions"], [
                dict(case="x@2", dropped_pairs=2, reason=dropped["drop_reason"])])
            row, = result["paired_metrics"]
            self.assertEqual((row["case"], row["pairs"]), ("x", 1))
            self.assertEqual(row["metrics"]["submit_us"]["median_pct"], -20)
            self.assertEqual(row["metrics"]["ITER_COMP_ACTIVE"]["median_pct"], -50)
            self.assertEqual({r["case"] for r in result["medians"]}, {"x@1"})
            if detail:
                self.assertEqual([r["start"] for r in result["windows"]], [0, 10])

    def test_empty_session_option_requires_paired_baseline(self):
        with self.assertRaisesRegex(ValueError, "--allow-empty-sessions requires --paired-baseline"):
            summarize(log("x@1 ref", 0, 10).splitlines(), io.BytesIO(sample(0, 1)),
                      allow_empty_sessions=True)

    def test_empty_session_option_preserves_valid_and_partially_covered_sessions(self):
        text = (log("x@1 ref", 0, 10) + log("x@1 alt", 10, 20) +
                log("x@2 alt", 20, 30) + log("x@2 ref", 30, 40) +
                log("x@2 ref", 40, 50) + log("x@2 alt", 50, 60))
        data = b"".join(sample(t, 6) for t in range(0, 50, 10))
        args = dict(paired_baseline="ref", metrics=True, window_totals=True)
        strict = summarize(text.splitlines(), io.BytesIO(data), **args)
        recovery = summarize(text.splitlines(), io.BytesIO(data), allow_empty_sessions=True, **args)
        self.assertEqual(recovery.pop("dropped_sessions"), [])
        self.assertEqual(recovery, strict)

    def test_empty_sessions_need_another_complete_session_of_the_same_case(self):
        first = log("x@1 ref", 0, 10) + log("x@1 alt", 10, 20)
        last = log("x@2 ref", 20, 30) + log("x@2 alt", 30, 40)
        data = sample(0, 6) + sample(10, 6)
        for text, raw in [
                (first + last.replace("x@2", "y@2"), data),
                (first.replace("x@1", "y@1") + last, data),
                (first + last.replace("x@2", "x"), data),
                (first.replace("x@1", "x") + last, data),
                (first + last, sample(0, 6)),
        ]:
            with self.subTest(text=text, bytes=len(raw)), self.assertRaisesRegex(
                    ValueError, "No complete counter pairs"):
                summarize(text.splitlines(), io.BytesIO(raw), paired_baseline="ref",
                          allow_empty_sessions=True)

    def test_empty_session_still_checks_variant_output_and_workload_without_metrics(self):
        first = log("x@1 ref", 0, 10) + log("x@1 alt", 10, 20)
        last = log("x@2 ref", 20, 30) + log("x@2 alt", 30, 40)
        data = sample(0, 6) + sample(10, 6)
        for old, new in [("x@2 alt", "x@2 other"), ("abc", "def"),
                         ("frames=2", "frames=1"), ("passes=3", "passes=6")]:
            with self.subTest(change=(old, new)), self.assertRaisesRegex(ValueError, "across sessions"):
                summarize((first + last.replace(old, new)).splitlines(), io.BytesIO(data),
                          paired_baseline="ref", allow_empty_sessions=True)

    def test_empty_session_rejects_malformed_pairs_and_missing_samples(self):
        first = log("x@1 ref", 0, 10) + log("x@1 alt", 10, 20)
        data = sample(0, 6) + sample(10, 6)
        for last in [log("x@2 ref", 20, 30),
                     log("x@2 alt", 20, 30) + log("x@2 alt", 30, 40),
                     log("x@2 ref", 20, 30) + log("x@2 alt", 30, 40, "bad")]:
            with self.subTest(last=last), self.assertRaises(ValueError):
                summarize((first + last).splitlines(), io.BytesIO(data), paired_baseline="ref",
                          allow_empty_sessions=True)
        text = log("x@1 ref", 1, 2) + log("x@1 alt", 10, 20)
        with self.assertRaisesRegex(ValueError, "No samples in window"):
            summarize(text.splitlines(), io.BytesIO(data), paired_baseline="ref", allow_empty_sessions=True)

    def test_metrics_report_fragment_overlap_without_discarding_pairs(self):
        text = (log("ref", 0, 10) + log("alt", 10, 20, us=15) +
                log("alt", 20, 30, us=8) + log("ref", 30, 40))
        rows = [[t, t + 10] + [0] * 512 for t in range(0, 40, 10)]
        rows[1][50] = 1
        data = b"".join(RECORD.pack(*r) for r in rows)
        for graphics in (False, True):
            lines = text.replace("rt=0", f"rt={int(graphics)}").splitlines()
            result = summarize(lines, io.BytesIO(data), paired_baseline="ref",
                               graphics=graphics, metrics=True)
            row, = result["paired_metrics"]
            self.assertEqual(row["metrics"]["submit_us"]["median_pct"], 15)
            if graphics:
                self.assertNotIn("no_fragment_pairs", row)
            else:
                self.assertEqual(row["no_fragment_pairs"], 1)
                self.assertEqual(row["no_fragment_metrics"]["submit_us"]["median_pct"], -20)

    def test_metrics_reject_mixed_sessions(self):
        text = (log("x@1 ref", 0, 10) + log("x@1 alt", 10, 20) +
                log("x@2 ref", 20, 30) + log("x@2 alt", 30, 40))
        data = b"".join(sample(t, 1) for t in range(0, 40, 10))
        with self.assertRaisesRegex(ValueError, "requires"):
            summarize(text.splitlines(), io.BytesIO(data), metrics=True)
        for change in [("x@2 alt", "x@2 other"), ("abc", "def"), ("frames=2", "frames=1")]:
            first, second = text.split("x@2 ref")
            mixed = first + "x@2 ref" + second.replace(*change)
            with self.assertRaisesRegex(ValueError, "across sessions"):
                summarize(mixed.splitlines(), io.BytesIO(data), paired_baseline="ref", metrics=True)

    def test_pairing_rejects_invalid_or_unusable_runs(self):
        a, b = log("0", 0, 10), log("1", 10, 20)
        data = sample(0, 1) + sample(10, 1)
        for text in [a, a + b.replace("frames=2 passes=3", "frames=3 passes=2"),
                     a + b + log("0", 20, 30) + log("2", 30, 40),
                     a + b + log("1", 20, 30) + log("1", 30, 40),
                     a + b + log("0", 20, 30) + log("1", 30, 40, "bad"),
                     a + log("1", 10, 30), log("0", 1, 2) + b]:
            with self.subTest(text=text), self.assertRaises(ValueError):
                summarize(text.splitlines(), io.BytesIO(data), paired_baseline="0")
        with self.assertRaisesRegex(ValueError, "Discontinuous"):
            summarize((a + b).splitlines(), io.BytesIO(sample(0, 1) + sample(20, 1)),
                      paired_baseline="0")

    def test_invalid_log_or_empty_window(self):
        run = log("0", 0, 10)
        for text in [run + log("1", 10, 20, "def"), run + log("1", 9, 18),
                     run.splitlines()[0], run.splitlines()[1], log("0", 1, 2)]:
            with self.subTest(log=text), self.assertRaises(ValueError):
                summarize(text.splitlines(), io.BytesIO(sample(0, 1) + sample(10, 1)))
