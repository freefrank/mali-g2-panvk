import io
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

from fsrun_summary import RECORD
from world_summary import counters, display, window_clocks, workload


class GameSummaryTest(unittest.TestCase):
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
