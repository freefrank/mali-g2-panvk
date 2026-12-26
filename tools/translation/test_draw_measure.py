import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from draw_measure import main, report, sweep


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
        result = report(self.folder, 0, True)
        self.assertNotIn("timestamps", result)
        runs = result["runs"]
        self.assertEqual(runs["dx0"]["elapsed_mean"], [5, 8.5])
        self.assertEqual(runs["vk1"]["elapsed_mean"], [6.5, 7])
        self.assertEqual(runs["vk0"]["record_submit"], [0.4, 0.4])
        self.assertEqual(runs["dx1"]["gpu"], [None, None])

    def test_timestamp_identity(self):
        for path in self.folder.glob("*.txt"):
            path.write_text(path.read_text().replace("warmup=3", "warmup=3 timestamps=0")
                            .replace("300 200\n", "300 0\n"))
        result = report(self.folder, 0, True)
        self.assertEqual(result["timestamps"], 0)
        self.assertEqual(result["runs"]["vk0"]["gpu"], [None, None])
        self.assertEqual(result["runs"]["dx1"]["wait"], [0.4, 0.4])
        path = self.folder / "0-1-dx0.txt"
        text = path.read_text()
        for old, new in [(" timestamps=0", ""), ("timestamps=0", "timestamps=1"),
                         ("500 0", "500 1"), ("500 0", "500")]:
            with self.subTest(new=new):
                path.write_text(text.replace(old, new))
                with self.assertRaises(ValueError):
                    report(self.folder, 0, True)

    def test_no_timestamps_cli(self):
        def client(command, *, stdout, **kwargs):
            self.assertEqual(command[1:], ["over", "69", "35", "3", "2", "2", "--no-timestamps"])
            key = Path(stdout.name).stem.split("-")[-1]
            self.assertEqual(Path(command[0]).name, "draw_" + key[:2] + ".exe")
            data = (self.folder / Path(stdout.name).name).read_text()
            stdout.write(data.replace("warmup=3", "warmup=3 timestamps=0")
                         .replace("300 200\n", "300 0\n").encode())

        args = ["draw_measure", "wine", str(self.folder / "out"), "--draw",
                "over", "69", "35", "3", "2", "2", "--no-timestamps"]
        with patch("sys.argv", args), patch("sys.stdout", new_callable=io.StringIO) as output, \
             patch("draw_measure.time"), patch("draw_measure.subprocess.run", side_effect=client) as run:
            main()
            self.assertEqual(run.call_count, 8)
            self.assertEqual(json.loads(output.getvalue())["timestamps"], 0)
        with patch("sys.argv", ["draw_measure", "read", str(self.folder), "--no-timestamps"]):
            with self.assertRaisesRegex(ValueError, "timestamp mode"):
                main()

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
