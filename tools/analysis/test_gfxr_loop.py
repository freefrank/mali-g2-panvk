import io
import unittest

from gfxr_loop import RECORD, intervals, split


def samples(*rows):
    data = io.BytesIO()
    for start, end, dispatches in rows:
        row = [start, end] + [0] * 512
        row[35] = dispatches
        data.write(RECORD.pack(*row))
    data.seek(0)
    return data


LOG = ["G2_REPLAY present 10", "G2_REPLAY restored 20", "G2_REPLAY present 30"]


class LoopTest(unittest.TestCase):
    def test_idle_boundaries(self):
        windows = list(intervals(LOG, 2))
        totals = split(windows, samples((0, 12, 50), (12, 16, 40), (16, 21, 2),
                                        (21, 28, 3), (28, 30, 1), (30, 33, 26)))
        self.assertEqual(totals["restore"]["ITER_COMP_JOB_COMPLETED"], 42)
        self.assertEqual(totals["frame"]["ITER_COMP_JOB_COMPLETED"], 4)
        self.assertEqual([w["samples"] for w in windows], [2, 2])

    def test_bad_replay(self):
        for lines in (LOG[:-1], LOG + ["FATAL"], LOG + [LOG[-1]], LOG[::-1], LOG[1:]):
            with self.assertRaises(ValueError):
                list(intervals(lines, 2))

    def test_missing_samples(self):
        for stream in (samples((10, 20, 4)), samples((11, 20, 4), (20, 30, 3)),
                       samples((10, 19, 4), (20, 30, 3)), samples((10, 3_000_000, 1)),
                       io.BytesIO(b"truncated")):
            with self.assertRaises(ValueError):
                split(list(intervals(LOG, 2)), stream)


if __name__ == "__main__":
    unittest.main()
