import io
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

from fsrun_summary import RECORD
from world_compare import compare
from world_summary import carry_stats, counters, display, display_stats, window_clocks, window_displays, workload
from world_trends import association, trends


class GameSummaryTest(unittest.TestCase):
    def test_carry_counts_only_complete_periods(self):
        rows = [f"{t}.001 42 43 I MESA : g2 carry: cmdbufs=100 idle=2 ahead=3 split={n} waits:"
                for t, n in [(10, 99), (15, 98), (20, 2), (25, 3), (30, 97)]]

        def measure(lines):
            return carry_stats(lines, 42, 11_000_000_000, 26_000_000_000)

        self.assertEqual(measure(rows), dict(intervals=2, duration_ms=10000,
                                             cmdbufs=200, splits=5, splits_per_s=0.5))
        self.assertEqual(measure([r.split("split=")[0] + "split=0 waits:" for r in rows])["splits"], 0)
        for bad in (rows[:2], rows[:2] + rows[3:], rows[::-1],
                    [rows[0].replace("42", "41"), *rows[1:]],
                    [rows[0].replace("43", "41"), *rows[1:]]):
            with self.assertRaises(ValueError):
                measure(bad)

    @staticmethod
    def window(t, ddr, frames=100):
        clocks = dict(samples=2, big_limit_mhz=3024, gpu_mhz=1593.6,
                      ddr_mhz=ddr, cpu_pll_c=65)
        return dict(ns=[t, t + 2], frames=frames, samples=400, sums=[frames * 20] * 512,
                    display=dict(fps=55), clocks=clocks)

    def test_matching_prioritizes_coverage_then_distance(self):
        a = [self.window(0, 6000), self.window(2, 6400)]
        b = [self.window(0, 5650), self.window(2, 6050, 110)]
        b[1]["sums"][4] //= 2
        b[1]["sums"][149] *= 2
        b[1]["display"]["fps"] = 59
        result = compare(a, b)
        self.assertEqual(result["pairs"], ((0, 0), (1, 1)))
        self.assertEqual(result["median_per_frame_pct"]["gpu"], -25)
        self.assertEqual(result["median_per_frame_pct"]["triangles"], 0)
        self.assertEqual(result["median_per_unit_pct"]["position_wait_per_warp"], -25)
        self.assertEqual(result["median_display_fps_delta"], 2)
        self.assertEqual(compare(a, b[1:])["pairs"], ((0, 0),))

    def test_no_unit_rate_with_missing_denominator(self):
        a, b = self.window(0, 6400), self.window(0, 6400)
        b["sums"][149] = 0
        result = compare([a], [b])
        self.assertIsNone(result["median_per_unit_pct"]["position_wait_per_warp"])
        self.assertEqual(result["median_per_frame_pct"]["position_wait"], 0)

    def test_matching_does_not_reverse_order(self):
        a = [self.window(0, 4200), self.window(2, 7500)]
        b = [self.window(0, 7500), self.window(2, 4200)]
        self.assertEqual(len(compare(a, b)["pairs"]), 1)

    def test_matching_rejects_different_work_or_clocks(self):
        a, b = self.window(0, 6400), self.window(0, 6400)
        b["clocks"]["big_limit_mhz"] = 2554
        b["sums"][453] *= 2
        result = compare([a], [b])
        self.assertFalse(result["pairs"])
        self.assertNotIn("median_display_fps_delta", result)
        self.assertEqual(result["rejected_combinations"],
                         {"big_limit_mhz": 1, "fragment_threads": 1})
        with self.assertRaises(ValueError):
            compare([a, a], [b])
        del b["clocks"]
        with self.assertRaises(ValueError):
            compare([a], [b])

    def test_clock_anchor_and_half_open_windows(self):
        rows = [[0, 0, 0, 1_500_000_000, 99, d * 1_000_000, 3000000, 64000]
                for d in (4200, 5400, 7500)]
        windows = [{"ns": [0, 2_000_000_000]}, {"ns": [2_000_000_000, 4_000_000_000]}]
        with TemporaryDirectory() as name:
            folder = Path(name)
            window_clocks(folder, rows, 0, windows)
            self.assertNotIn("clocks", windows[0])
            (folder / "begin").write_text("900.00 600.00\n")
            (folder / "up").write_text("900.00 0\n901.0 0\n902.0 0\n")
            window_clocks(folder, rows, 0, windows)
            self.assertEqual(windows[0]["clocks"]["ddr_mhz"], 4800)
            self.assertEqual(windows[1]["clocks"]["ddr_mhz"], 7500)
            with self.assertRaises(ValueError):
                window_clocks(folder, rows[1:], 0, windows)

    def test_workload_uses_own_frame_intervals(self):
        lines = [f"[vk] t=1.0 frame {frame} 55 fps max 25ms level - "
                 "(200 draws, 0 skipped, 30 passes, 15 dispatches (5 chained), "
                 "10 flushes, wait 2ms, compile 1 (waited 1ms), fbcopy 0 (read 8, breaks 2), "
                 "upload 2.5MB, binds 4 pipe 80 sets, gpu mem 1MB)" for frame in (50, 60, 75, 90)]
        data = workload(lines, 55, 75)
        self.assertEqual(data["frames"], 25)
        self.assertEqual(data["per_frame"]["draws"], 16)
        self.assertEqual(data["per_frame"]["upload_mb"], 0.2)
        self.assertEqual(workload(lines[:1], 0, 50)["frames"], 0)

    def test_ring_overlap_pending_and_long_frame(self):
        ms = 1000000
        rows = [f"1 {t * ms} 5" for t in (5, 15, 32, 15, 32, 65, 82, 99)]
        rows += ["0 0 0", "0 9223372036854775807 0", "16666666", "at 71"]
        result = display(rows, 10 * ms, 99 * ms)
        self.assertEqual(result["frames"], 4)
        self.assertEqual(result["over25_ms"], 1)
        self.assertEqual(result["p99_ms"], 33)
        with self.assertRaises(ValueError):
            display(rows, 10 * ms, 100 * ms)

    def test_crossings_counted_once_and_old_windows_marked(self):
        ms = 1_000_000
        trace = [t * ms for t in (0, 20, 50, 75, 100, 120, 151, 180, 200)]
        windows = [self.window(t, 6000) for t in range(4)]
        for i, w in enumerate(windows):
            w["ns"] = [50 * ms * i, 50 * ms * (i + 1)]
        window_displays(trace, windows)
        overall = display_stats(trace, 0, 200 * ms)
        result = trends(windows)
        self.assertTrue(result["includes_crossings"])
        self.assertEqual(result["over25_ms"], overall["over25_ms"])
        self.assertEqual(result["intervals"], overall["frames"] - 1)
        self.assertEqual(windows[1]["display"]["fps"], 40)
        del windows[0]["display"]["incoming_gap_ns"]
        with self.assertRaises(ValueError):
            trends(windows)
        for w in windows[1:]:
            del w["display"]["incoming_gap_ns"]
        old = trends(windows)
        self.assertFalse(old["includes_crossings"])
        self.assertEqual((old["over25_ms"], old["intervals"]), (1, 4))
        windows[2]["ns"][0] += 1
        with self.assertRaises(ValueError):
            trends(windows)

    def test_load_confounding_and_constant_metrics(self):
        # A common trend hides an inverse relation within each load level.
        load = [1, 1, 2, 2, 3, 3]
        x = [10, 11, 20, 21, 30, 31]
        y = [11, 10, 21, 20, 31, 30]
        result = association(x, y, load)
        self.assertGreater(result["raw"], 0.98)
        self.assertEqual(result["controlling_triangles_per_frame"], -1)
        self.assertIsNone(association(load, x, load)["controlling_triangles_per_frame"])
        self.assertIsNone(association([1] * 6, x, load)["raw"])
        self.assertIsNone(association(range(6), x, load)["adjacent"])

    def test_midpoint_at_boundary_and_per_frame_totals(self):
        def record(t):
            return RECORD.pack(t, t + 10, 0, 0, 0, 0, t, *([0] * 507))

        data = b"".join(record(i) for i in range(0, 60, 10))
        points = [(15, 0, ""), (35, 2, ""), (55, 5, "")]
        result = counters(io.BytesIO(data), points)
        self.assertEqual(result["samples"], 4)
        self.assertEqual([w["sums"][4] for w in result["windows"]], [30, 70])
        self.assertEqual(result["per_frame"]["GPU_ACTIVE"], 20)
        for stream in (data[:-1], data[:-RECORD.size], data[:RECORD.size] + data[2*RECORD.size:]):
            with self.assertRaises(ValueError):
                counters(io.BytesIO(stream), points)
