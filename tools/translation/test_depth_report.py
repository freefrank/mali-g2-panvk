import unittest

from depth_report import compare
from measure import summarize


def report(depth=1, *, abi="wine", wide=False):
    adapter = "1234567890abcdef" * (1 if abi == "wine" else 2)
    build = "16ff748bd71a866" + ("+ (v3.2+)" if abi == "wine" else "")
    key = abi, "chain", 256, 128, 1, 3, "12345678", adapter, False, depth

    def run(api, elapsed, record, wait):
        row = (record, 1000, wait, 0, record + 1000 + wait, record + 1000)
        return key, api, [row], {"elapsed": elapsed}

    runs = [run("vulkan", 34000, 1000, 6000)]
    if wide:
        runs.append(run("vulkan-uav", 62000, 8000, 1000))
    runs.extend([run("d3d12", 30000, 2000, 2000), run("d3d12", 50000, 4000, 8000)])
    if wide:
        runs.append(run("vulkan-uav", 68000, 8000, 1000))
    runs.append(run("vulkan", 36000, 1000, 6000))
    return dict(units="microseconds per batch", pairs=["median", "p95"],
                cases=[summarize(runs)], vkd3d_proton=build)


class DepthReportTests(unittest.TestCase):
    def test_elapsed_includes_drain_and_medians_are_independent(self):
        row, = compare([report(3, wide=True), report()])["cases"]
        low, high = row["depths"]
        self.assertEqual([low["inflight"], high["inflight"]], [1, 3])
        self.assertNotIn("dx_minus_uav", low)
        self.assertEqual(high["elapsed_mean_us"], {"d3d12": 40, "vulkan": 35, "vulkan-uav": 65})
        self.assertEqual(high["dx_minus_vk"], dict(
            elapsed_mean_us=5, forward_us=-4, reverse_us=14, same_direction=False,
            record_submit_median_us=2, wait_median_us=-1))
        self.assertEqual(high["dx_minus_uav"], dict(
            elapsed_mean_us=-25, forward_us=-32, reverse_us=-18, same_direction=True,
            record_submit_median_us=-5, wait_median_us=4))

    def test_per_abi_devices_and_cross_abi_shader_outputs(self):
        host, guest = report(abi="linux-arm64"), report()
        result = compare([guest, host])
        self.assertEqual(len(result["devices"]), 2)
        self.assertEqual([case["abi"] for case in result["cases"]], ["linux-arm64", "wine"])
        guest["cases"][0]["hash"] = "f00dcafe"
        with self.assertRaisesRegex(ValueError, "hashes"):
            compare([guest, host])

    def test_reject_unverified_or_different_builds_and_devices(self):
        for build in ("", "a987654+ (v3.2+)", "16ff748bd71a866"):
            with self.subTest(build=build), self.assertRaises(ValueError):
                compare([report(), dict(report(2), vkd3d_proton=build)])
        other = report(2)
        other["cases"][0]["adapter"] = "f000000000000000"
        with self.assertRaisesRegex(ValueError, "GPU"):
            compare([report(), other])

    def test_reject_ambiguous_depths_or_mismatched_totals(self):
        with self.assertRaisesRegex(ValueError, "duplicate"):
            compare([report(), report()])
        mixed = report()
        mixed["cases"].extend(report(2)["cases"])
        with self.assertRaisesRegex(ValueError, "mixed"):
            compare([mixed])
        for key, value in (("inflight", None), ("dx_minus_vk_elapsed_mean_us", 0)):
            bad = report()
            bad["cases"][0][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                compare([bad])

    def test_shared_is_a_distinct_workload(self):
        basic, shared = report(), report()
        shared["cases"][0].update(shared=True, hash="badcafe0")
        self.assertEqual(len(compare([basic, shared])["cases"]), 2)

    def test_invalid_sweeps_and_non_measure_json(self):
        for runs in ([34], [34, 38], [70, 0], [34, float("nan")]):
            bad = report()
            bad["cases"][0]["vulkan"]["run_elapsed_mean_us"] = runs
            with self.subTest(runs=runs), self.assertRaisesRegex(ValueError, "elapsed"):
                compare([bad])
        for bad in ([], {"cases": {}}, {"driver.so": "a" * 64}):
            with self.assertRaisesRegex(ValueError, "measure.py"):
                compare([bad])


if __name__ == "__main__":
    unittest.main()
