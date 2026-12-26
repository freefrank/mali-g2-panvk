import contextlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

from tls_verify import ISA, main, scan_reverse_pairs


def tls(op, offset, reg, width=32, **fields):
    info = dict(src0=482, fau_page_index=1, offset=offset, staging_register_index=reg,
                sr_count=width // 32, message_slot_index=0, flow=1)
    info.update(fields)
    return op, f"i{width}", info


def pair(op, base=8, reg=4):
    return [tls(op, base, reg + 1), tls(op, base + 4, reg)]


STORE = pair("STORE")
LOAD = pair("LOAD", reg=62)
CODE = STORE + LOAD
NOP = ("NOP", "", dict(flow=1))
END = ("NOP", "", dict(flow=15))


class ReverseScanTests(unittest.TestCase):
    def test_both_orders_multiple_reads_and_disjoint_slots(self):
        for stores in (STORE, STORE[::-1]):
            for loads in (LOAD, LOAD[::-1]):
                code = stores + [NOP] + loads + pair("LOAD", reg=0)
                result = scan_reverse_pairs(code)
                self.assertEqual(result, [dict(offset=8, pairs=[
                    dict(op="STORE", pcs=[0, 1], register=4),
                    dict(op="LOAD", pcs=[3, 4], register=62),
                    dict(op="LOAD", pcs=[5, 6], register=0)])])
        code = CODE + pair("STORE", base=0) + pair("LOAD", base=0)
        self.assertEqual([r["offset"] for r in scan_reverse_pairs(code)], [0, 8])

    def test_require_one_store_and_at_least_one_load(self):
        for code in (STORE, LOAD, LOAD + LOAD, STORE + STORE + LOAD):
            with self.subTest(code=code):
                self.assertEqual(scan_reverse_pairs(code), [])

    def test_every_access_must_use_the_same_reversed_pairing(self):
        for extra in ([tls("LOAD", 12, 8)], [tls("STORE", 0, 8, 128)],
                      [tls("LOAD", 8, 62, 64)], [tls("LOAD", 8, 4), tls("LOAD", 12, 5)]):
            with self.subTest(extra=extra):
                self.assertEqual(scan_reverse_pairs(CODE + extra), [])
        self.assertEqual(len(scan_reverse_pairs(CODE + [tls("LOAD", 0, 11)])), 1)

    def test_bad_shapes_hints_and_registers(self):
        for invalid in ([tls("STORE", 8, 4), tls("STORE", 12, 5)],
                        [STORE[0], tls("LOAD", 12, 4)],
                        [STORE[0], tls("STORE", 12, 2)],
                        [STORE[0], tls("STORE", 12, 4, src0=480)],
                        [STORE[0], tls("STORE", 12, 4, fau_page_index=0)],
                        [STORE[0], tls("STORE", 12, 4, access=1)],
                        [STORE[0], tls("STORE", 12, 4, sr_count=2)],
                        [STORE[0], tls("STORE", 12, 4, 64)]):
            with self.subTest(invalid=invalid):
                self.assertEqual(scan_reverse_pairs(invalid + LOAD), [])
        for base, reg in ((4, 4), (8, 5), (8, 64), (-8, 4)):
            with self.subTest(base=base, reg=reg):
                code = pair("STORE", base, reg) + pair("LOAD", base, reg)
                self.assertEqual(scan_reverse_pairs(code), [])

    def test_adjacency_and_control_flow(self):
        into_second = ("BRANCH", "", dict(offset=8, src0=1, combine=0, flow=0))
        into_first = ("BRANCH", "", dict(offset=0, src0=1, combine=0, flow=0))
        for code in ([STORE[0], NOP, STORE[1]] + LOAD,
                     [into_second] + CODE,
                     [tls("STORE", 8, 5, flow=15), STORE[1]] + LOAD):
            with self.subTest(code=code):
                self.assertEqual(scan_reverse_pairs(code), [])
        self.assertEqual(len(scan_reverse_pairs([into_first] + CODE)), 1)
        with self.assertRaisesRegex(ValueError, "Invalid branch target"):
            scan_reverse_pairs([("BRANCH", "", dict(offset=3))] + CODE)

    def test_unknown_and_subword_tls(self):
        for extra in (("UNKNOWN", "", dict(flow=0)), tls("LOAD", 8, 0, 16)):
            with self.subTest(extra=extra):
                self.assertEqual(scan_reverse_pairs(CODE + [extra]), [])

    def test_cli_dump_raw_and_argument_validation(self):
        isa = ISA(15)

        def run(*args):
            output, error = io.StringIO(), io.StringIO()
            with patch.object(sys, "argv", ["tls_verify.py", *map(str, args)]), \
                    contextlib.redirect_stdout(output), contextlib.redirect_stderr(error):
                try:
                    main()
                    status = 0
                except SystemExit as exc:
                    status = exc.code
            return status, output.getvalue(), error.getvalue()

        with tempfile.TemporaryDirectory() as tmp:
            raw, dump = Path(tmp) / "raw", Path(tmp) / "dump"
            data = b"".join(struct.pack("<Q", isa.encode(op, kind, **fields))
                            for op, kind, fields in CODE + [END])
            raw.write_bytes(data)
            dump.write_bytes(struct.pack("<4I", 0, len(data), 0, 0) + data)
            for args in (("--raw", raw), (dump,)):
                status, output, _ = run("--scan-reverse", *args)
                self.assertEqual(status, 0)
                result = json.loads(output)
                self.assertEqual(result["reverse_tls_candidates"], scan_reverse_pairs(CODE))
                self.assertEqual(result["code_words"], len(CODE) + 1)
            for args in ((), (dump, dump), (dump, "--compacted-size", 16)):
                self.assertEqual(run("--scan-reverse", *args)[0], 2)
            status, output, _ = run(dump)
            self.assertEqual(status, 0)
            self.assertTrue(json.loads(output)["expanded_tls_equal"])


if __name__ == "__main__":
    unittest.main()
