import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

import fragment_matches as fm
from live_frames import RECORD


INDICES = (51, 52, 392, 395, 396, 397, 398, 399, 400, 401, 402, 404, 436, 437, 455, 483, 493)


def sample(start, changes=None):
    row = [start, start + 10] + [0] * 512
    row[51], row[397] = 1, 100000
    for index, value in (changes or {}).items():
        row[index] = value
    return RECORD.pack(*row)


class FragmentMatchesTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.a, self.b, self.c = (Path(tmp.name) / name for name in "abc")

    def test_g2_layout(self):
        path = Path(__file__).resolve().parents[1] / "references/libGPUCounters-2.5.0/Mali G2.xml"
        if not path.is_file():
            self.skipTest("optional libGPUCounters reference is not installed")
        blocks = ("GPU Front-end", "Tiler", "Memory System", "Shader Core")
        layout = {}
        for block in ET.parse(path).findall("CounterBlock"):
            name = block.get("type")
            if name in blocks:
                base = 2 + 128 * blocks.index(name)
                for counter in block.findall("Counter"):
                    layout[base + int(counter.get("index"))] = (name, counter.get("name"))
        self.assertEqual(fm.COUNTERS, tuple((i, *layout[i]) for i in INDICES))

    def test_numeric_order_and_whole_file_indices(self):
        self.a.write_bytes(sample(10, {51: 0}) + sample(20, {52: 10}) + sample(30, {52: 2})
                           + sample(40, {52: 2}) + sample(50) + sample(60))
        self.b.write_bytes(sample(80, {52: 2, 499: 123}))
        self.c.write_bytes(sample(90, {52: 10}))
        result = fm.analyze([self.a, self.b, self.c])
        self.assertEqual(result["files"][0], dict(path=str(self.a), samples=6, eligible=5))
        low, high = result["matches"]
        self.assertEqual([low["values"][1], high["values"][1]], [2, 10])
        self.assertEqual(low["files"], [dict(file=0, count=2, indices=[2, 3]),
                                        dict(file=1, count=1, indices=[0])])
        self.assertEqual(high["files"], [dict(file=0, count=1, indices=[1]),
                                         dict(file=2, count=1, indices=[0])])

    def test_every_counter_is_significant(self):
        self.a.write_bytes(sample(10))
        self.b.write_bytes(b"".join(sample(i * 10, {index: 100001})
                                    for i, index in enumerate(INDICES)))
        self.assertEqual(fm.analyze([self.a, self.b])["matches"], [])

    def test_filters_and_cli(self):
        changes = [{51: 0}, {51: 2}, {398: 1}, {401: 1}, {397: 99999}, {}]
        for path, start in [(self.a, 0), (self.b, 100)]:
            path.write_bytes(b"".join(sample(start + 10 * i, c) for i, c in enumerate(changes)))
        self.assertEqual([f["eligible"] for f in fm.analyze([self.a, self.b])["files"]], [1, 1])
        output = subprocess.check_output([sys.executable, "-B", fm.__file__, "--min-quads",
                                          "99999", self.a, self.b], text=True)
        result = json.loads(output)
        self.assertEqual(output.strip(), json.dumps(result, separators=(",", ":")))
        self.assertEqual([m["values"][5] for m in result["matches"]], [99999, 100000])

    def test_invalid_captures(self):
        self.a.write_bytes(sample(10))
        with self.assertRaisesRegex(ValueError, "at least two"):
            fm.analyze([self.a])
        with self.assertRaisesRegex(ValueError, "nonnegative"):
            fm.analyze([self.a, self.b], -1)
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            fm.analyze([self.a, self.a])
        for data, reason in [(sample(10), "Duplicate"), (b"", "Empty"),
                             (sample(20) + b"x", "truncated"), (sample(20, {1: 20}), "timestamps"),
                             (sample(30, {1: 20}), "timestamps"),
                             (sample(10) + sample(19, {51: 0}), "timestamps")]:
            self.b.write_bytes(data)
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                fm.analyze([self.a, self.b])


if __name__ == "__main__":
    unittest.main()
