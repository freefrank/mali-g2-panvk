import tempfile
import unittest
from pathlib import Path

import blit_pairs as bp


class BlitPairsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.log = self.root/"pairs.log"
        lines = []
        for i, version in enumerate("abba"):
            lines.append(version)
            for j, name in enumerate(("nearest", "linear")):
                start = 100 + 200*i + 100*j
                end = start + (50 if version == "a" else 40)
                lines.append(f"filter={name} pixels=4608000 bad_pixels=0")
                lines.append(f"filter={name} iterations=1 submit_wait_us=0.0 "
                             f"start_raw_ns={start} end_raw_ns={end}")
        self.log.write_text("\n".join(lines))

    def sample(self, name, start, stop):
        times = range(start, stop, 10)
        with (self.root/(name+".bin")).open("wb") as f:
            for t in times:
                r = [0]*514
                r[0], r[1] = t, t+10
                r[6], r[50], r[51] = 100, 70, 2
                f.write(bp.RECORD.pack(*r))
        (self.root/(name+".log")).write_text(f"{len(times)} samples, 0 lost")

    def test_interrupted_coverage_keeps_original_pairs(self):
        self.sample("perf", 50, 350)
        self.sample("perf2", 460, 900)
        result = bp.compare(self.root, "a", "b")["summary"]
        self.assertEqual(result["nearest"]["gpu_per_job"]["pairs"], 2)
        linear = result["linear"]
        self.assertEqual(linear["gpu_per_job"]["pairs"], 1)
        self.assertEqual(linear["fragment_per_job"]["old"], 35)
        self.assertEqual(linear["submit_wait_us"]["lower"], 2)
        self.assertAlmostEqual(linear["submit_wait_us"]["paired_pct"], -20)

    def test_reject_lost_samples(self):
        self.sample("perf", 0, 900)
        (self.root/"perf.log").write_text("90 samples, 1 lost")
        with self.assertRaisesRegex(ValueError, "lost"):
            bp.compare(self.root, "a", "b")

    def test_reject_bad_pixels(self):
        self.log.write_text(self.log.read_text().replace("bad_pixels=0", "bad_pixels=1", 1))
        with self.assertRaisesRegex(ValueError, "verification"):
            bp.compare(self.root, "a", "b")

    def test_reject_wrong_order(self):
        self.log.write_text(self.log.read_text().replace("\nb\n", "\na\n", 1))
        with self.assertRaisesRegex(ValueError, "different drivers"):
            bp.compare(self.root, "a", "b")


if __name__ == "__main__":
    unittest.main()
