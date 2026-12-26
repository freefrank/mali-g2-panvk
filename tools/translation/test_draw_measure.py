import tempfile
import unittest
from pathlib import Path

from draw_measure import report, sweep


class DrawSweep(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        for i, (stem, key) in enumerate(sweep(0)):
            api = "d3d12" if key[:2] == "dx" else "vulkan"
            (self.folder / (stem + ".txt")).write_text(
                f"draw api={api} abi=wine blend=over size=69x35 layers=3 draws=2 samples=2 warmup=3\n"
                "adapter=f403000000000000\nverified pixels=2415 hash=408e46ce\n"
                f"process_ns=0 caller_ns=0 elapsed_ns={10000 + i * 1000}\n"
                "ns 0 100 200 300 200\nns 1 200 300 500 0\n")
            if api == "d3d12":
                (self.folder / (stem + ".log")).write_text(
                    "vkd3d_instance_init: vkd3d-proton - build: aa1122.\n")

    def test_order_and_units(self):
        runs = report(self.folder, 0, True)["runs"]
        self.assertEqual(runs["dx0"]["elapsed_mean"], [5, 8.5])
        self.assertEqual(runs["vk1"]["elapsed_mean"], [6.5, 7])
        self.assertEqual(runs["vk0"]["record_submit"], [0.4, 0.4])
        self.assertEqual(runs["dx1"]["gpu"], [None, None])

    def test_bad_pair(self):
        for old, new in [("hash=408e46ce", "hash=00000000"), ("pixels=2415", "pixels=2414"),
                         ("f403", "f404"), ("layers=3", "layers=2"), ("ns 1 ", "ns 0 "),
                         ("api=d3d12", "api=vulkan"), ("elapsed_ns=17000", "elapsed_ns=1000"),
                         ("aa1122", "aa1123")]:
            with self.subTest(old=old):
                path = self.folder / ("0-1-dx0.log" if old == "aa1122" else "0-1-dx0.txt")
                data = path.read_text()
                path.write_text(data.replace(old, new))
                with self.assertRaises(ValueError):
                    report(self.folder, 0, True)
                path.write_text(data)
