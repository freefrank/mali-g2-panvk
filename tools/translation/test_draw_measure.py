import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from draw_measure import main, report, sweep

DIAG = ("draw_wait sample=0 execute_ns=100 signal_ns=100 wait_ns=300\n"
        "draw_wait sample=1 execute_ns=260 signal_ns=40 wait_ns=500\n")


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

    def test_inflight_slots_and_drain(self):
        path = self.folder / "0-0-dx0.txt"
        single = path.read_text()
        for p in self.folder.glob("*.txt"):
            p.write_text(p.read_text().replace("samples=2 warmup=3", "samples=3 warmup=3 inflight=2")
                         .replace("hash=408e46ce", "hash=408e46ce slot=0\nverified pixels=2415 hash=408e46ce slot=1")
                         .replace("200 300 200", "200 0 200") + "ns 2 20 30 1500 400\n")
        result = report(self.folder, 0, True)
        self.assertEqual(result["inflight"], 2)
        pair = result["runs"]["dx0"]
        self.assertEqual(pair["fill_submit"], [0.3, 0.3])
        self.assertEqual(pair["steady_mean"], [1, 1])
        self.assertEqual(pair["drain_wait"], [1.5, 1.5])
        valid = path.read_text()
        for bad in (single, valid.replace("slot=1", "slot=0"), valid.replace("ce slot=1", "cd slot=1"),
                    valid.replace("200 0 200", "200 1 200"), valid.replace("inflight=2", "inflight=5")):
            with self.subTest(bad=bad):
                path.write_text(bad)
                with self.assertRaises(ValueError):
                    report(self.folder, 0, True)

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
        def client(command, *, stdout, env, **kwargs):
            self.assertEqual(command[1:], ["over", "69", "35", "3", "2", "2", "--no-timestamps"])
            key = Path(stdout.name).stem.split("-")[-1]
            self.assertEqual(Path(command[0]).name, "draw_" + key[:2] + ".exe")
            self.assertEqual(env["PANVK_G2_ALPHA_ONE"], key[-1])
            self.assertEqual(env["PANVK_G2_BATCH_SPLIT"], "0")
            self.assertEqual(env["DX_BENCH_WAIT_DIAG"], "0")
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

    def test_batch_split_cli(self):
        def client(command, *, stdout, stderr, env, **kwargs):
            path = Path(stdout.name)
            self.assertEqual(env["PANVK_G2_ALPHA_ONE"], "1")
            self.assertEqual(env["PANVK_G2_BATCH_SPLIT"], path.stem[-1])
            self.assertEqual(env["DX_BENCH_WAIT_DIAG"], "1")
            stdout.write((self.folder / path.name).read_bytes())
            if "dx" in path.stem:
                stderr.write(DIAG.encode())

        out = self.folder / "split"
        args = ["draw_measure", "wine", str(out), "--draw", "over", "69", "35", "3", "2", "2",
                "--batch-split", "--wait-diag"]
        with patch("sys.argv", args), patch("sys.stdout", new_callable=io.StringIO) as output, \
             patch("draw_measure.time"), patch("draw_measure.subprocess.run", side_effect=client):
            main()
            result = json.loads(output.getvalue())
        self.assertEqual(result["sweep"], "PANVK_G2_BATCH_SPLIT")
        self.assertEqual(result["alpha_one"], 1)
        self.assertTrue(result["wait_diag"])
        self.assertEqual(result["runs"]["dx1"]["execute"], [0.18, 0.18])
        self.assertEqual(result["runs"]["dx0"]["signal"], [0.07, 0.07])
        self.assertNotIn("execute", result["runs"]["vk0"])
        self.assertEqual(report(out, 0, False), result)
        (out / "draw_mode.json").write_text('{"batch_split":false,"wait_diag":false}')
        for flag in ("batch_split", "wait_diag"):
            with self.assertRaisesRegex(ValueError, "requested sweep mode"):
                report(out, 0, False, **{flag: True})
        (out / "draw_mode.json").write_text('{"batch_split":1,"wait_diag":false}')
        with self.assertRaisesRegex(ValueError, "invalid sweep mode"):
            report(out, 0, False)

    def test_wide_tile_grid_and_all_targets(self):
        hashes = [f"{i:08x}" for i in range(6)]

        def client(command, *, stdout, env, **kwargs):
            key = Path(stdout.name).stem.split("-")[-1]
            self.assertEqual(env["PANVK_G2_WIDE_TILE"], key[-1])
            self.assertEqual(env["PANVK_G2_BATCH_SPLIT"], "0")
            self.assertEqual(env["PANVK_G2_ALPHA_ONE"], "1")
            self.assertEqual(command[-3:], ["--inflight=2", "--targets=6", "--grid"])
            text = (self.folder / Path(stdout.name).name).read_text()
            text = text.replace("warmup=3", "warmup=3 inflight=2 targets=6 grid=64x36")
            text = text.replace("100 200 300 200", "100 200 0 200")
            verified = "\n".join(
                f"verified pixels=2415 hash={digest} slot={slot} target={i}"
                for slot in range(2) for i, digest in enumerate(hashes))
            stdout.write(text.replace("verified pixels=2415 hash=408e46ce", verified).encode())

        out = self.folder / "wide"
        args = ["draw_measure", "wine", str(out), "--draw", "over", "69", "35", "3", "2", "2",
                "--targets", "6", "--grid", "--wide-tile", "--inflight", "2"]
        with patch("sys.argv", args), patch("sys.stdout", new_callable=io.StringIO) as output, \
             patch("draw_measure.time"), patch("draw_measure.subprocess.run", side_effect=client):
            main()
            result = json.loads(output.getvalue())
        self.assertEqual(result["sweep"], "PANVK_G2_WIDE_TILE")
        self.assertEqual(result["grid"], "64x36")
        self.assertEqual(result["target_hashes"], hashes)
        self.assertEqual(report(out, 0, False), result)
        path = out / "0-1-vk1.txt"
        original = path.read_text()
        for before, after in (("target=5", "target=4"), (" slot=1", " slot=0"),
                              ("00000004 slot=1", "00000005 slot=1"),
                              ("hash=00000002", "hash=00000003"), (" grid=64x36", "")):
            path.write_text(original.replace(before, after))
            with self.subTest(before=before), self.assertRaises(ValueError):
                report(out, 0, False)

    def test_incompatible_sweep_modes(self):
        for opts in (["--wide-tile"], ["--wide-tile", "--targets", "6", "--batch-split"]):
            args = ["draw_measure", "wine", str(self.folder / "bad"), "--draw",
                    "off", "69", "35", "1", "1", "2", *opts]
            with patch("sys.argv", args), patch("sys.stderr", new_callable=io.StringIO), \
                 self.assertRaises(SystemExit) as exc:
                main()
            self.assertEqual(exc.exception.code, 2)
            self.assertFalse((self.folder / "bad").exists())

    def test_legacy_wait_logs(self):
        for path in self.folder.glob("*.log"):
            path.write_text(path.read_text() + DIAG)
        with patch("sys.argv", ["draw_measure", "read", str(self.folder), "--batch-split",
                                "--wait-diag", "--require-vkd3d"]), \
             patch("sys.stdout", new_callable=io.StringIO) as output:
            main()
            result = json.loads(output.getvalue())
            self.assertEqual(result["runs"]["dx0"]["wait"], [0.4, 0.4])
            self.assertEqual(result["runs"]["dx1"]["signal"], [0.07, 0.07])
        for bad in ("", DIAG + DIAG, DIAG.replace("sample=1", "sample=0"),
                    DIAG.replace("execute_ns=260", "execute_ns=261"),
                    DIAG.replace("wait_ns=300", "wait_ns=301"), DIAG.replace("40 ", "-40 ")):
            with self.subTest(bad=bad):
                (self.folder / "0-1-dx0.log").write_text(bad)
                with self.assertRaisesRegex(ValueError, "draw_wait"):
                    report(self.folder, 0, False, wait_diag=True)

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
