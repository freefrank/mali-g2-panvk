import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path

from fsrun_pair import run
from fsrun_summary import windows


FAKE = """
import os, sys, time
mode, behavior, *log = sys.argv[1:]
assert os.environ['FSRUN_STREAM'] == '1'
if log:
    with open(log[0], 'a+') as f:
        f.seek(0)
        session = len(f.readlines()) // 2
        print(mode, file=f)
print('FSRUN_READY', flush=True)
for i, line in enumerate(sys.stdin):
    assert line == 'run\\n'
    if behavior == 'exit':
        sys.exit(1)
    if behavior == 'timeout':
        time.sleep(20)
    value = int(behavior == 'change' and mode == 'new' and i == 1)
    if behavior == 'restart':
        value = session
    start = time.monotonic_ns()
    print(f'FSRUN_WINDOW start_ns={start} end_ns={start+1}')
    print(f'FSRUN_RESULT rt=1 frames=2 passes=1 frame_us={i} hash={value:016x}', flush=True)
"""


@unittest.skipUnless(os.name == "posix", "fsrun_pair uses POSIX pipes")
class PairTests(unittest.TestCase):
    def measure(self, behavior):
        log = io.StringIO()
        with contextlib.redirect_stdout(log):
            run("probe", ["old", "new"], [sys.executable, "-c", FAKE, "{mode}", behavior],
                pairs=2, warmup=1, timeout=1 if behavior == "timeout" else 10)
        return windows(log.getvalue().splitlines(), 0, graphics=True)

    def test_warmup_and_order(self):
        runs = self.measure("ok")
        self.assertEqual([(r["mode"], r["submit_us"]) for r in runs],
                         [("old", 1), ("new", 1), ("new", 2), ("old", 3)])

    def test_changed_output(self):
        with self.assertRaisesRegex(ValueError, "hash"):
            self.measure("change")

    def test_fresh_workers_and_launch_order(self):
        with tempfile.TemporaryDirectory() as tmp:
            launches = Path(tmp) / "launches"
            command = [sys.executable, "-c", FAKE, "{mode}", "ok", str(launches)]
            log = io.StringIO()
            with contextlib.redirect_stdout(log):
                run("test", ["old", "new"], command, pairs=5, warmup=1, timeout=10, sessions=2)
            self.assertEqual(launches.read_text().splitlines(), ["old", "new", "new", "old"])
            runs = windows(log.getvalue().splitlines(), 0, graphics=True)
            self.assertEqual([r["case"] for r in runs], ["test@1"] * 6 + ["test@2"] * 4)
            self.assertEqual([r["mode"] for r in runs[::2]], ["old", "new", "old", "new", "old"])
            self.assertEqual([r["submit_us"] for r in runs[6:8]], [1, 1])

    def test_hash_must_match_across_sessions(self):
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            command = [sys.executable, "-c", FAKE, "{mode}", "restart", tmp + "/launches"]
            with self.assertRaisesRegex(ValueError, "hash"):
                run("test", ["old", "new"], command, pairs=2, warmup=0, timeout=10, sessions=2)

    def test_worker_exit(self):
        with self.assertRaisesRegex(RuntimeError, "exited"):
            self.measure("exit")

    def test_worker_timeout(self):
        with self.assertRaises(TimeoutError):
            self.measure("timeout")
