"""Offline checks for the compact compute summary. Run with python -m unittest discover."""
import struct
import unittest

from frame_capture import analyze, summarize


def event(stamp, message):
    return f"PANVK_G2_V1 pid=7 tid=9 t={stamp} {message}\n"


def record(idx, start, end, grid="16x4x1", flags="sd"):
    return f" pprofcs {idx} abcdef01 512 8x8x1 {grid} {flags} {start} {end}\n"


def fragment(slot, start, end, shader="deadbeef"):
    return (event(1, f"draw slot={slot} vs=01234567 bytes=128 fs={shader} "
                     "fbytes=128 fregs=32 ftls=0 finstrs=12 ftex=3") +
            event(1, f"pprofjob slot={slot} draws=1") +
            f" pprof {32768+slot} 32x16 t256 rt1 d1 p1 {start} {end} 0 0\n")


class ComputeSummaryTests(unittest.TestCase):
    def test_pass_signatures_survive_position_changes_and_separate_queries(self):
        def job(slot, start, end, *, query=None, store=1):
            text = fragment(slot, start, end).replace(
                "rt1 d1 p1", f"rt1 z0 ld0 st{store:x} f84 d1 p1 w68")
            if query is not None:
                text = text.replace("ftex=3", f"ftex=3 sample={query}")
            return text

        log = (event(0, "pprof begin freq=1000") + event(1, "frame_boundary 1")
               + job(4, 10, 20, query=0) + job(5, 15, 18, store=2)
               + event(2, "frame_boundary 2") + job(6, 22, 24, query=9)
               + job(7, 26, 34, query=0) + job(8, 35, 36, store=2)
               + event(3, "frame_boundary 3") + record(8, 11, 13))
        profile = {}
        analyze(log, profile=profile)
        none, measured, untagged = profile["fragment_passes"]
        self.assertEqual((none["queries"], none["jobs"], none["intervals"]), ("none", 2, 2))
        # Neither the other fragment nor the compute dispatch counts as isolated time.
        self.assertEqual(none["mean_ms"], (10 - 3 - 2 + 8) / 2)
        self.assertEqual((measured["queries"], measured["mean_ms"]), ("all", 1))
        self.assertEqual((untagged["queries"], untagged["ms_per_job"]), ("untagged", 0.5))
        self.assertNotEqual(untagged["layout"], none["layout"])
        self.assertNotIn("isolated", none)

    def fragments(self, suffixes, extra="", *, raster=False):
        log = event(0, "pprof begin freq=1000000000") + event(1, "frame_boundary 1")
        for slot, suffix in enumerate(suffixes, 2):
            log += event(1, f"draw slot={slot} vs=01234567 bytes=128 {suffix}")
            log += event(1, f"pprofjob slot={slot} why=0 passes=1 draws=1")
            log += f" pprof {32768+slot} 32x16 t256 rt1 z1 ld0 st1 f84 d1 p1 w68 1000000 2100000 0 0\n"
        log += event(1, "dispatch_id 1 precomp=0") + record(1, 1, 900000)
        log += event(2, "frame_boundary 2") + extra
        counters = bytearray()
        for i in range(24):
            data = [100000*i, 100000*(i+1)] + [0]*512
            data[34], data[50] = int(i < 9), int(10 <= i < 21)
            data[412], data[498] = 500, 35
            if raster:
                # Only samples 11..19 survive the guard on both edges.
                data[396], data[397] = (10, 40) if i == 11 else (1, 10)
                data[400], data[401], data[402] = 3, 8, 2
                data[499] = 12 if 11 <= i <= 19 else 100
            counters.extend(struct.pack("<514Q", *data))
        profile = {}
        frames = analyze(log, counters=counters, profile=profile)
        return frames[0], profile

    def test_overlapping_fragment_jobs_share_samples(self):
        tag = "fs=deadbeef fbytes=128 fregs=32 ftls=0 finstrs=12 ftex=3"
        frame, profile = self.fragments([tag, tag])
        self.assertEqual(frame["fragment_draws"][2][0]["texture"], 3)
        group, = profile["fragment_groups"]
        self.assertEqual([job["position"] for job in group["jobs"]], [1, 2])
        self.assertEqual(group["jobs"][0]["shaders"], ("deadbeef",))
        self.assertEqual((group["samples"], group["tex_per_kcycle"]), (9, 70))
        self.assertIsNone(group["partial_quads_pct"])
        self.assertIsNone(group["early_kill_per_raster_pct"])
        self.assertIsNone(group["late_kill_per_test_pct"])
        self.assertNotIn("fragment_passes", profile)

    def test_isolated_pass_counters(self):
        tag = "fs=deadbeef fbytes=128 fregs=32 ftls=0 finstrs=12 ftex=3"
        _, profile = self.fragments([tag], raster=True)
        row, = profile["fragment_passes"]
        self.assertEqual(row["isolated"], dict(samples=9, ms=0.9, raster_quads=120,
                                               early_kills=27, late_tests=72, late_kills=18))

    def test_fragment_ratios_pool_only_complete_samples(self):
        _, profile = self.fragments(["", ""], raster=True)
        group, = profile["fragment_groups"]
        self.assertEqual(group["vary_per_kcycle"], 24)
        self.assertEqual(group["raster_quads"], 120)
        self.assertEqual(group["partial_quads_pct"], 15)
        self.assertEqual(group["early_kill_per_raster_pct"], 22.5)
        self.assertEqual(group["late_kill_per_test_pct"], 25)

    def test_exclusive_fragment_sets_across_presents_without_counters(self):
        log = (event(0, "pprof begin freq=1000") + event(1, "frame_boundary 1") +
               fragment(4, 10, 30) + fragment(5, 15, 23, "0123abcd") +
               event(2, "frame_boundary 2") + fragment(6, 27, 38) +
               event(3, "frame_boundary 3") + event(4, "frame_boundary 4") +
               record(8, 11, 12) + " pprof 9 32x16 t256 rt1 d1 p1 25 26 19 21\n")
        profile = {}
        analyze(log, profile=profile)
        a = dict(position=1, draws=1, shaders=("deadbeef",))
        b = dict(position=2, draws=1, shaders=("0123abcd",))
        # The two frames overlap at [27,30). Outside jobs split both sets.
        # A alone has 7 + 8 ticks, A+B has 6. The empty third frame counts.
        self.assertEqual(profile["exclusive_fragment_groups"], [
            dict(jobs=[a], intervals=2, mean_ms=5),
            dict(jobs=[a, b], intervals=1, mean_ms=2),
        ])
        unaligned = {}
        analyze(log, counters=bytes(514 * 8), profile=unaligned)
        self.assertIn("skipped", unaligned)
        self.assertEqual(unaligned["exclusive_fragment_groups"], profile["exclusive_fragment_groups"])

    def test_exclusive_fragment_groups_omit_busy_or_incomplete_traces(self):
        start = (event(0, "pprof begin freq=1000") + event(1, "frame_boundary 1") +
                 fragment(1, 10, 20))
        for extra in (record(9, 10, 20), event(1, "pprofjob slot=2 draws=1"),
                      event(1, "dispatch_id 3 precomp=0")):
            with self.subTest(extra=extra):
                profile = {}
                analyze(start + extra + event(2, "frame_boundary 2"), profile=profile)
                self.assertNotIn("exclusive_fragment_groups", profile)

    def test_coverage_join_after_final_boundary_and_unknowns(self):
        tag = "fs=deadbeef fbytes=128 fregs=32 ftls=0 finstrs=12 ftex=3"
        frame, profile = self.fragments(
            [tag + suffix for suffix in (" sample=1", " sample=65536", " sample=0", " sample=2", "")],
            " coverage 2 0\n coverage 1 91\n")
        draws = [records[0] for records in frame["fragment_draws"].values()]
        self.assertEqual([d.get("sample_id") for d in draws], [1, 65536, 0, 2, None])
        self.assertEqual([d.get("passed_samples") for d in draws], [91, None, None, 0, None])
        self.assertNotIn("passed_samples", draws[-1])
        self.assertEqual(len(profile["fragment_groups"][0]["jobs"]), 5)
        summary = summarize([frame], struct.pack("<514Q", 0, 1, *([0]*512)))
        c = summary["fragment_coverage"]
        self.assertEqual((c["measured_draws"], c["missing_draws"], c["unavailable_draws"],
                          c["untagged_draws"]), (2, 1, 1, 1))
        self.assertEqual([(r["position"], r["mean_passed_samples"]) for r in c["top"]],
                         [(1, 91), (4, 0)])
        self.assertEqual((c["top"][0]["instructions"], c["top"][0]["texture"]), (12, 3))

    def test_coverage_groups_exclude_partial_measurements(self):
        log = event(1, "frame_boundary 1")
        for slot, ids in enumerate(((1, 2), (3, 4), (), (5,)), 1):
            for i in ids:
                log += event(slot, f"draw slot={slot} vs=01234567 bytes=128 fs=deadbeef "
                                   f"fbytes=128 fregs=32 ftls=0 finstrs=12 ftex=3 sample={i}")
            log += event(slot, f"pprofjob slot={slot} draws={2 if slot == 4 else len(ids)}")
            log += f" pprof {slot} 32x16 t256 rt1 d1 p1 1 2 0 0\n"
            log += event(slot+1, f"frame_boundary {slot+1}")
        log += " coverage 1 40\n coverage 2 30\n coverage 3 500\n coverage 5 900\n"
        c = self.summary(log)["fragment_coverage"]
        self.assertEqual((c["intervals"], c["excluded_intervals"]), (3, 1))
        row, = c["top"]
        self.assertEqual((row["position"], row["fs"]), (1, "deadbeef"))
        self.assertEqual((row["measured_intervals"], row["mean_passed_samples"]), (2, 35))

    def test_incomplete_fragment_work_is_not_zero_coverage(self):
        log = (event(1, "frame_boundary 1") +
               event(1, "draw slot=1 vs=01234567 bytes=128 fs=deadbeef "
                     "fbytes=128 fregs=32 ftls=0 finstrs=12 ftex=3 sample=1") +
               event(1, "pprofjob slot=1 draws=1") + event(2, "frame_boundary 2") +
               " pprof 1 32x16 t256 rt1 d1 p1 3 0 1 2\n coverage 1 0\n")
        coverage = self.summary(log)["fragment_coverage"]
        self.assertEqual(coverage["missing_draws"], 1)
        self.assertEqual(coverage["top"], [])

    def test_coverage_ids_are_unique_and_bounded(self):
        tag = "fs=deadbeef fbytes=128 fregs=32 ftls=0 finstrs=12 ftex=3"
        with self.assertRaisesRegex(ValueError, "Repeated draw sample"):
            self.fragments([tag + " sample=1"] * 2)
        with self.assertRaisesRegex(ValueError, "Repeated coverage"):
            self.fragments([tag], " coverage 1 4\n coverage 1 5\n")
        with self.assertRaisesRegex(ValueError, "Malformed draw sample"):
            self.fragments([tag + " sample=65537"])
        for bad in ("0 3", "65537 5", "3 -1", "1"):
            with self.assertRaisesRegex(ValueError, "Malformed coverage"):
                self.fragments([tag], f" coverage {bad}\n")
        self.fragments([tag + " sample=0"] * 2)

    def test_legacy_and_incomplete_fragment_identities(self):
        frame, profile = self.fragments([""])
        self.assertNotIn("fragment_draws", frame)
        self.assertIsNone(profile["fragment_groups"][0]["jobs"][0]["shaders"])
        _, profile = self.fragments(["fs=truncated"])
        self.assertNotIn("fragment_groups", profile)

    def test_fragment_samples_exclude_other_stages_and_partial_overlaps(self):
        for extra in (record(9, 1300000, 1400000),
                      " pprof 7 32x16 t256 rt1 d1 p1 0 0 1300000 1400000\n",
                      " pprof 7 32x16 t256 rt1 d1 p1 1300000 1400000 0 0\n"):
            _, profile = self.fragments([""], extra)
            self.assertFalse(profile.get("fragment_groups"))

    def test_stalls_count_each_sample_once_even_across_stages(self):
        def row(t, active, tex, lsc):
            data = [t, t+1] + [0]*512
            for idx in active:
                data[idx] = 1
            data[498], data[502] = tex, lsc
            return struct.pack("<514Q", *data)
        counters = (row(0, [34], 7, 9) + row(1, [34, 134], 4, 6) +
                    row(2, [], 3, 0) + row(3, [34], 5, 4))
        log = event(0, "frame_boundary 1") + event(1, "frame_boundary 2")
        result = summarize(analyze(log), counters)
        groups = result["stalls_by_sample_activity"]
        self.assertEqual(groups["compute"], {"samples": 2, "tex": 12, "lsc": 13})
        self.assertEqual(groups["compute+tiler"]["tex"], 4)
        self.assertEqual(groups["none"]["tex"], 3)
        self.assertEqual(sum(g["tex"] for g in groups.values()), result["counter_totals"]["EXEC_MSG_STALLED_TEX"])

    def summary(self, log):
        return summarize(analyze(log), struct.pack("<514Q", 0, 1, *([0]*512)))

    def test_only_complete_present_intervals_and_complete_timings(self):
        log = event(0, "pprofcs begin freq=1000")
        log += event(0, "dispatch_id 99 precomp=0")
        log += event(1, "frame_boundary 1")
        log += event(1, "dispatch_id 1 precomp=0")
        log += event(1, "dispatch_id 2 precomp=0")
        log += event(2, "frame_boundary 2")
        log += event(2, "dispatch_id 3 precomp=0")  # Missing, excluded from tails.
        log += event(3, "frame_boundary 3")  # No shader dispatch, contributes zero.
        log += event(4, "frame_boundary 4")
        log += event(4, "dispatch_id 4 precomp=0")
        log += event(5, "frame_boundary 5")
        log += event(5, "dispatch_id 98 precomp=0")  # Incomplete final interval.
        log += record(99, 1, 900) + record(98, 1, 999)
        log += record(1, 10, 12) + record(2, 11, 13) + record(4, 30, 31, "8x2x1", "si")
        summary = self.summary(log)
        self.assertEqual(summary["intervals"], 4)
        self.assertEqual(summary["missing_gpu"], 1)
        details = summary["top_compute_details"]["abcdef01"]
        self.assertEqual((details["timed_intervals"], details["excluded_intervals"]), (3, 1))
        self.assertEqual((details["median_ms"], details["p95_ms"], details["max_ms"]), (1, 3, 3))
        self.assertEqual(details["shapes"][0]["dispatches"], 2)
        self.assertEqual(details["shapes"][0]["local"], (8, 8, 1))
        self.assertFalse(details["shapes"][0]["indirect"])
        self.assertTrue(details["shapes"][1]["indirect"])

    def test_shape_limit_and_precompiled_flags(self):
        log = event(0, "pprofcs begin freq=1000") + event(1, "frame_boundary 1")
        for i in range(1, 6):
            log += event(1, f"dispatch_id {i} precomp=1") + record(i, 10*i, 10*i+1, f"{i}x1x1", "pi")
        log += event(2, "frame_boundary 2")
        shapes = self.summary(log)["top_compute_details"]["abcdef01"]["shapes"]
        self.assertEqual(len(shapes), 3)
        self.assertTrue(all(s["precompiled"] and s["indirect"] for s in shapes))
        detail = self.summary(log)["top_compute_details"]["abcdef01"]
        self.assertEqual((detail["matched_dispatches"], detail["shape_variants"]), (5, 5))

    def test_unknown_clock_keeps_existing_behavior(self):
        log = event(1, "frame_boundary 1") + event(1, "dispatch_id 1 precomp=0")
        log += event(2, "frame_boundary 2") + record(1, 10, 20)
        self.assertEqual(self.summary(log)["top_compute_details"], {})

    def test_wls_waits_only_in_complete_intervals(self):
        start = event(1, "frame_boundary 1")
        end = event(2, "frame_boundary 2")
        self.assertNotIn("wls_waits", self.summary(start + end))
        log = event(0, "wls_wait bytes=999999999") + start
        log += event(1, "wls_wait bytes=113246208") * 2 + end
        log += event(3, "frame_boundary 3") + event(3, "wls_wait bytes=226492416")
        log += event(4, "frame_boundary 4") + event(4, "wls_wait bytes=999999999")
        self.assertEqual(self.summary(log)["wls_waits"], {
            "intervals": 2, "count": 3, "max_per_interval": 2, "max_active_bytes": 226492416})
        with self.assertRaisesRegex(ValueError, "Malformed WLS"):
            self.summary(start + event(1, "wls_wait bytes=") + end)


if __name__ == "__main__":
    unittest.main()
