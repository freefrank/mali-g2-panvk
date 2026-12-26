import io
import unittest

from fsrun_summary import RECORD
from world_summary import counters, display


class GameSummaryTest(unittest.TestCase):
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
