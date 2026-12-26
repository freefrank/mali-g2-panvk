import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import live_frames as live


class LiveFramesTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.d = Path(tmp.name)
        self.win = self.d / "win"
        self.win.mkdir()
        for i, start in enumerate((1, 401)):
            rows = [f"0 {t} 0" for t in range(start, start+501, 10)]
            (self.win / f"{i}.sf").write_text("\n".join(["8333333", *rows, "1 9223372036854775807 0"]))
        (self.win / "list").write_text("game#1\ngame#1\n")
        windows = [[mode, [a, a+1000, 10, 20], [a+90, a+1090, 10, 20]]
                   for mode, a in zip(live.ORDER, range(10, 810, 100))]
        (self.d / "windows.json").write_text(json.dumps(windows))
        with (self.d / "perf.bin").open("wb") as f:
            for t in range(1000, 1900, 10):
                row = [t, t+10] + [0]*512
                row[6], row[34], row[35], row[51] = 100, 50, 10, 2
                row[8], row[291], row[410], row[421], row[423] = 91, 4, 5, 7, 12
                row[431], row[442], row[443], row[447] = 43, 56, 23, 9
                row[395], row[396], row[397], row[400] = 21, 31, 93, 52
                row[436], row[437], row[499] = 23, 38, 17
                f.write(live.RECORD.pack(*row))
        (self.d / "perf.log").write_text("90 samples, 0 lost")

    def test_pending_and_conflicting_ready_times(self):
        (self.win / "0.sf").write_text("8333333\n0 100 0\n0 200 9223372036854775807\n0 300 290\n")
        (self.win / "1.sf").write_text("8333333\n0 200 180\n0 300 288\n0 400 405\n")
        ready = {}
        self.assertEqual(live.presents(self.win, ready=ready), [100, 200, 300, 400])
        self.assertEqual(ready, {200: 180, 300: None})

    def test_long_ready_and_late_present_are_distinct(self):
        # Equal present gaps. Only the second one was long before presentation.
        windows = [[100, 125, 150], [300, 325, 350], [400, 425]]
        ready = {100: 95, 125: 110, 150: 135, 300: 290, 350: 340, 400: 388, 425: 388}
        result = live.layer_timing(0, [[t*10**6 for t in w] for w in windows],
                                   {p*10**6: r*10**6 for p, r in ready.items()}, 500, 60)
        self.assertEqual(result["intervals"], 5)
        self.assertEqual(result["ready_pairs"], 2)
        self.assertEqual(result["present_over20"], 5)
        self.assertEqual(result["present_over20_with_ready"], 2)
        self.assertEqual(result["both_over20"], 1)
        self.assertEqual(result["long_gap_delay_change_ms"], 5)
        self.assertEqual(result["gpu_cycles_per_second"], 4000)
        self.assertEqual(result["gpu_cycles_per_second_at_target"], 6000)

    def test_layer_summary_keeps_modes_when_ready_missing(self):
        rows = live.summarize(self.d, target_fps=60)["refresh"]["layer_timing"]
        self.assertEqual([r["mode"] for r in rows], [0, 1])
        for r in rows:
            self.assertEqual(r["ready_pairs"], 0)
            self.assertIsNone(r["ready_to_present_ms"])
            self.assertIsNone(r["long_gap_delay_change_ms"])
            self.assertEqual(r["gpu_cycles_per_present"], 100)

    def test_actual_present_deduplication_and_raw_clock_offset(self):
        result = live.summarize(self.d)
        self.assertEqual(result["slot"], 6)
        self.assertEqual(len(live.presents(self.win)), 91)
        self.assertEqual([r["intervals"] for r in result["runs"]], [8]*8)
        self.assertEqual(result["medians"][0]["gpu_per_frame"], 100)
        self.assertEqual(result["medians"][1]["compute_per_frame"], 50)
        for name, value in (("gpu_iter_active", 91), ("l2_ar_stalled", 4),
                            ("compute_warps", 5), ("tex_input_flits", 7),
                            ("tex_tfch_stalled", 12), ("ls_read_short", 43),
                            ("lsc_read_beats", 56), ("lsc_external_read_beats", 23),
                            ("lsc_write_beats", 9), ("fragment_warps", 21),
                            ("partial_quads", 31), ("raster_quads", 93),
                            ("early_zs_killed_quads", 52), ("vary_stalled", 17),
                            ("vary_slots_32", 23), ("vary_slots_16", 38)):
            self.assertEqual(result["medians"][1][name + "_per_frame"], value)

    def test_counter_ratios_sum_events_before_normalizing(self):
        # The first window has five intervals, the others eight. Its two
        # nonempty samples also have different denominators.
        path = self.win / "0.sf"
        path.write_text("\n".join(line for line in path.read_text().splitlines()
                                  if line not in ("0 31 0", "0 41 0", "0 51 0")))
        path = self.d / "perf.bin"
        rows = [list(r) for r in live.RECORD.iter_unpack(path.read_bytes())]
        for row in rows:
            row[396] = row[397] = row[499] = row[412] = 0
            row[400] = 0
        rows[1][400:403] = (15, 40, 20)
        rows[31][400:403] = (75, 60, 10)
        for i, counts in ((1, (12, 20, 3, 100)), (2, (2, 80, 1, 900)),
                          (9, (99, 100, 99, 100)),  # between windows
                          (31, (10, 200, 10, 2000)), (11, (0, 0, 0, 100))):
            rows[i][396], rows[i][397], rows[i][499], rows[i][412] = counts
        path.write_bytes(b"".join(live.RECORD.pack(*row) for row in rows))
        result = live.summarize(self.d)
        first, second = result["runs"][:2]
        self.assertEqual(first["partial_quads_per_frame"], 14/5)
        self.assertEqual((first["early_kill_per_raster_pct"], first["late_kill_per_test_pct"]), (15, 50))
        self.assertEqual((first["partial_quads_pct"], first["vary_per_kcycle"]), (14, 4))
        self.assertIsNone(second["partial_quads_pct"])
        self.assertEqual(second["vary_per_kcycle"], 0)
        self.assertEqual(result["counter_ratios"], [
            dict(mode=0, partial_quads_pct=8, vary_per_kcycle=14000/3000,
                 early_kill_per_raster_pct=30, late_kill_per_test_pct=30),
            dict(mode=1, partial_quads_pct=None, vary_per_kcycle=0,
                 early_kill_per_raster_pct=None, late_kill_per_test_pct=None),
        ])

    def test_switched_layer(self):
        (self.win / "list").write_text("game#1\ngame#2\n")
        with self.assertRaisesRegex(ValueError, "layer"):
            live.summarize(self.d)

    def test_refresh_rounding_and_mixed_rates(self):
        path = self.win / "0.sf"
        path.write_text(path.read_text().replace("8333333", "16666667"))
        default = live.summarize(self.d)
        self.assertNotIn("refresh", default)
        result = live.summarize(self.d, target_fps=60)
        check = result.pop("refresh")
        self.assertEqual(result, default)
        self.assertEqual([c["intervals"] for c in check["cadence"]], [32, 32])
        self.assertNotIn("refresh_intervals", check["cadence"][0])
        self.assertEqual(check["period_ns_counts"], {"16666667": 1, "8333333": 1})
        self.assertEqual(check["below_target"], [])
        self.assertEqual(live.summarize(self.d, target_fps=60.01)["refresh"]["below_target"],
                         ["0.sf"])

    def test_cadence_counts_actual_intervals_and_keeps_long_frames(self):
        ticks = [8_333_333, 16_666_666, 16_667_001, 25_000_000, 41_666_666]
        c = live.cadence(None, ticks, {"0.sf": 8_333_333})
        self.assertEqual(c["refresh_intervals"], {"1": 1, "2": 2, "3": 1, "5": 1})
        self.assertEqual(c["over20_pct"], 40)
        self.assertAlmostEqual(c["fps"], 5e9 / sum(ticks))
        self.assertAlmostEqual(c["max_ms"], 41.666666)

    def test_longest_interval_keeps_gpu_work_in_present_gap(self):
        path = self.win / "0.sf"
        lines = [line for line in path.read_text().splitlines()
                 if line not in ("0 31 0", "0 41 0", "0 51 0")]
        path.write_text("\n".join(lines))
        result = live.summarize(self.d, target_fps=60)
        gaps = result["refresh"]["longest_intervals"]
        self.assertEqual(len(gaps), 8)
        self.assertEqual(gaps[0], dict(start_ns=21, end_ns=61, duration_ms=40/1e6,
                                       samples=4, gpu_cycles=400, compute_jobs=40, fragment_jobs=8))
        self.assertEqual(gaps[1]["samples"], 1)
        self.assertEqual(result["runs"][0]["intervals"], 5)
        with self.assertRaisesRegex(ValueError, "fixed view"):
            live.summarize(self.d, fixed_view=True, target_fps=60)

    def test_short_gap_without_counter_sample_has_unknown_work(self):
        gap = live.longest_interval([1, 2], [1], [(2005,)], [0, 1000], [10, 1010])
        self.assertEqual(gap["samples"], 0)
        self.assertIsNone(gap["gpu_cycles"])
        self.assertIsNone(gap["compute_jobs"])

    def test_devfreq_excludes_transitions_and_allows_unavailable_domains(self):
        readings = [[n + t, {"gpufreq_top": hz}] for n in range(0, 800, 100)
                    for t, hz in [(10, 1), (21, 2), (31, 2), (50, 3), (99, 4)]]
        path = self.d / "devfreq.json"
        path.write_text(json.dumps(readings))
        for run in live.summarize(self.d)["runs"]:
            self.assertEqual(run["devfreq_hz_counts"]["gpufreq_top"], {"2": 2, "3": 1})
            self.assertEqual(run["devfreq_hz_counts"]["gpufreq_core"], {})
        path.write_text(json.dumps(readings[:-5]))
        with self.assertRaisesRegex(ValueError, "Missing devfreq"):
            live.summarize(self.d)

    def test_cli_reports_slow_dump_without_dropping_counters(self):
        path = self.win / "1.sf"
        path.write_text(path.read_text().replace("8333333", "20000000"))
        cmd = [sys.executable, "-B", live.__file__, "read", self.d, "--fixed-view", "--target-fps"]
        slow = subprocess.run([*cmd, "60"], capture_output=True, text=True)
        self.assertEqual(slow.returncode, 1)
        self.assertIn("1.sf", slow.stderr)
        result = json.loads(slow.stdout)
        self.assertEqual(result["refresh"]["below_target"], ["1.sf"])
        self.assertEqual(result["refresh"]["min_hz"], 50)
        self.assertEqual(result["medians"][0]["gpu_per_frame"], 100)
        ok = subprocess.run([*cmd, "50"], capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(ok.stdout)["refresh"]["below_target"], [])

    def test_invalid_refresh_inputs(self):
        for target in (0, -1, float("inf"), float("nan")):
            with self.subTest(target=target), self.assertRaisesRegex(ValueError, "target FPS"):
                live.summarize(self.d, target_fps=target)
        path = self.win / "0.sf"
        original = path.read_text()
        for header in ("", "0", "-1", "not-a-period", "1 2 3"):
            path.write_text(original.replace("8333333", header))
            with self.subTest(header=header), self.assertRaisesRegex(ValueError, "period.*0.sf"):
                live.summarize(self.d, target_fps=60)

    def test_fixed_view_rejects_inconsistent_work_per_present(self):
        self.assertEqual(live.summarize(self.d, fixed_view=True)["medians"][0]["compute_jobs_per_present"], 10)
        perf = self.d / "perf.bin"
        rows = [list(r) for r in live.RECORD.iter_unpack(perf.read_bytes())]
        for row in rows[:10]:
            row[35] = 2
        perf.write_bytes(b"".join(live.RECORD.pack(*r) for r in rows))
        self.assertEqual(live.summarize(self.d)["runs"][0]["compute_jobs_per_present"], 2)
        with self.assertRaisesRegex(ValueError, "compute_jobs_per_present"):
            live.summarize(self.d, fixed_view=True)

    def test_missing_history(self):
        (self.win / "1.sf").write_text("8333333\n1 800 0\n")
        with self.assertRaisesRegex(ValueError, "non-overlapping"):
            live.summarize(self.d)

    def test_counter_loss(self):
        (self.d / "perf.log").write_text("90 samples, 1 lost")
        with self.assertRaisesRegex(ValueError, "lost"):
            live.summarize(self.d)

    def test_idvs_counters_per_present(self):
        path = self.d / "perf.bin"
        rows = [list(row) for row in live.RECORD.iter_unpack(path.read_bytes())]
        for row in rows:
            row[136], row[141] = 301, 99
            row[151], row[166], row[194], row[201], row[492] = 50, 2, 12, 70, 31
        path.write_bytes(b"".join(live.RECORD.pack(*row) for row in rows))
        m = live.summarize(self.d)["medians"][0]
        self.assertEqual(m["triangles_per_present"], 301)
        self.assertEqual(m["visible_primitives_per_present"], 99)
        self.assertEqual(m["position_warps_per_frame"], 50)
        self.assertEqual(m["varying_warps_per_frame"], 2)
        self.assertEqual(m["position_wait_per_frame"], 12)
        self.assertEqual(m["visible_dvs_per_frame"], 70)
        self.assertEqual(m["dvs_warps_per_frame"], 31)

    def test_steady_records_one_group_without_a_live_file(self):
        out = self.d / "steady"
        out.mkdir()
        windows = json.loads((self.d / "windows.json").read_text())
        marks = [t for _, a, b in windows for t in (a, b)]
        with patch.object(live, "process_start", return_value=7123), \
                patch.object(live, "mark", side_effect=marks), patch.object(live.time, "sleep"), \
                patch.object(live.subprocess, "Popen") as proc:
            proc.return_value.poll.return_value = None
            proc.return_value.wait.return_value = 0
            live.sample(out, None, 77, "counter_timeline", None)
        (self.d / "win").rename(out / "win")
        perf = (self.d / "perf.bin").read_bytes()
        rows = [list(row) for row in live.RECORD.iter_unpack(perf)]
        for i, row in enumerate(rows):
            row[136] = i // 10
        (out / "perf.bin").write_bytes(b"".join(live.RECORD.pack(*row) for row in rows))
        (out / "perf.log").write_text((self.d / "perf.log").read_text())
        cmd = [sys.executable, "-B", live.__file__, "read", out, "--fixed-view", "--target-fps", "60"]
        result = json.loads(subprocess.run(cmd, capture_output=True, text=True, check=True).stdout)
        self.assertIsNone(result["slot"])
        self.assertEqual([r["mode"] for r in result["runs"]], [None] * 8)
        self.assertEqual(len(result["medians"]), 1)
        self.assertEqual(result["medians"][0]["triangles_per_present"], 3.5)
        self.assertEqual(result["counter_ratios"], [
            dict(mode=None, partial_quads_pct=100/3, vary_per_kcycle=None,
                 early_kill_per_raster_pct=5200/93, late_kill_per_test_pct=None)])
        self.assertIsNone(result["runs"][0]["vary_per_kcycle"])
        self.assertEqual(result["refresh"]["below_target"], [])

    def test_steady_rejects_partial_or_mixed_windows(self):
        (self.d / "slot.json").write_text("null")
        path = self.d / "windows.json"
        windows = json.loads(path.read_text())
        with self.assertRaisesRegex(ValueError, "steady"):
            live.summarize(self.d)
        path.write_text(json.dumps([[None, a, b] for _, a, b in windows[:-1]]))
        with self.assertRaisesRegex(ValueError, "steady"):
            live.summarize(self.d)

    def test_steady_checks_process_identity_and_stops_sampler(self):
        for name, last in (("reused", 777), ("gone", RuntimeError("Game process exited"))):
            with self.subTest(name=name):
                out = self.d / name
                out.mkdir()
                with patch.object(live, "process_start", side_effect=[123, 123, last]), \
                        patch.object(live, "mark"), patch.object(live.time, "sleep"), \
                        patch.object(live.subprocess, "Popen") as proc:
                    proc.return_value.poll.return_value = None
                    with self.assertRaisesRegex(RuntimeError, "Game process"):
                        live.sample(out, None, 77, "counter_timeline", None)
                    proc.return_value.terminate.assert_called_once()
                    proc.return_value.wait.assert_called_once()
                self.assertFalse((out / "windows.json").exists())

    def test_process_stat_handles_parentheses_and_zombies(self):
        stat = "77 (some ) process) S " + "5 " * 18 + "12345 9 10"
        with patch.object(Path, "read_text", side_effect=[stat, stat.replace(") S ", ") Z "), FileNotFoundError()]):
            self.assertEqual(live.process_start(77), 12345)
            with self.assertRaisesRegex(RuntimeError, "exited"):
                live.process_start(77)
            with self.assertRaisesRegex(RuntimeError, "exited"):
                live.process_start(77)

    def test_live_slot_isolated_and_restored(self):
        for index in (7, 8):
            with self.subTest(index=index):
                self.check_live_slot(index)

    def check_live_slot(self, index):
        slot = self.d / "live"
        original = b"\xff"*256
        slot.write_bytes(original)
        out = self.d / f"sample{index}"
        out.mkdir()
        seen = []
        def read_slots():
            seen.append(live.struct.unpack_from("<iii", slot.read_bytes(), 4 * (index - 1)))
        with patch.object(live, "check_mapping"), patch.object(live, "mark", side_effect=read_slots), \
                patch.object(live.time, "sleep"), patch.object(live.subprocess, "Popen") as proc:
            proc.return_value.poll.return_value = None
            proc.return_value.wait.return_value = 0
            live.sample(out, slot, 1, "counter_timeline", index)
        self.assertEqual(seen, [(-1, m, -1) for m in live.ORDER for _ in range(2)])
        self.assertEqual(slot.read_bytes(), original)
        self.assertEqual(json.loads((out / "slot.json").read_text()), index)

    def test_sampler_failure_restores_slot(self):
        data = b"\xff"*256
        slot = self.d / "live"
        slot.write_bytes(data)
        out = self.d / "failed"
        out.mkdir()
        with patch.object(live, "check_mapping"), patch.object(live, "mark"), \
                patch.object(live.time, "sleep"), patch.object(live.subprocess, "Popen"):
            with self.assertRaisesRegex(RuntimeError, "stopped"):
                live.sample(out, slot, 1, "counter_timeline")
        self.assertEqual(slot.read_bytes(), data)
        self.assertFalse((out / "windows.json").exists())
