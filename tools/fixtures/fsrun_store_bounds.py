"""Check robust SSBO stores, partial rows and a full extra row outside the descriptor.

glslangValidator -V --target-env vulkan1.1 fsrun_store_bounds.comp -o bounds.spv
python3 fsrun_store_bounds.py prepare
for n in 4 20 60 64 68 128 4194304; do
    . ./bounds-$n.env
    FSRUN_DUMP=actual "$FSRUN" "$ICD" bounds.spv 1 1 1
    python3 fsrun_store_bounds.py check "$n" actual
done

For timing, source bounds-4194304.env and set FSRUN_RESET_s0b0=0. The writes
are independent of prior output, including across passes in one submission.
"""

import argparse
from pathlib import Path
import struct


SIZES = (4, 20, 60, 64, 68, 128, 1 << 22)
SEED = 0x72b48fe1
ROW = struct.Struct("<16I")
SENTINEL = b"\xa5"


def row_count(n):
    return (n + ROW.size - 1) // ROW.size + 1


def size_bytes(text):
    n = int(text)
    if n <= 0 or n % 4 or row_count(n) > 65535 * 64:
        raise argparse.ArgumentTypeError("expected a positive multiple of 4 fitting 65535 groups")
    return n


def prepare(n):
    rows = row_count(n)
    Path(f"initial-{n}.bin").write_bytes(SENTINEL * (rows * ROW.size))
    Path(f"params-{n}.bin").write_bytes(struct.pack("<II8x", rows, SEED))
    Path(f"bounds-{n}.env").write_text(
        f"export FSRUN_GROUPS={(rows + 63) // 64}x1 FSRUN_ROBUST=1 FSRUN_OUTPUT=s0b0\n"
        f"export FSRUN_SSBO_s0b0=initial-{n}.bin FSRUN_SSBO_RANGE_s0b0={n} FSRUN_RESET_s0b0=1\n"
        f"export FSRUN_UBO_s0b1=params-{n}.bin\n",
        encoding="ascii", newline="\n")


def check(n, path):
    total = row_count(n) * ROW.size
    if path.stat().st_size != total:
        raise SystemExit(f"{path}: expected {total} bytes, found {path.stat().st_size}")
    masks = [i * 0x45d9f3b for i in range(1, 17)]
    with path.open("rb") as actual:
        for offset in range(0, n, ROW.size):
            x = (SEED + (offset // ROW.size) * 0x9e3779b9) & 0xffffffff
            expected = ROW.pack(*(x ^ mask for mask in masks))[:n - offset]
            got = actual.read(len(expected))
            if got != expected:
                raise SystemExit(f"{path}: row at byte {offset}, expected {expected.hex()}, got {got.hex()}")
        if actual.read() != SENTINEL * (total - n):
            raise SystemExit(f"{path}: sentinel changed past descriptor range {n}")
    print(f"{path}: {n} data bytes match, {total - n} sentinel bytes intact")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("prepare").add_argument("sizes", nargs="*", type=size_bytes, default=SIZES)
    verify = commands.add_parser("check")
    verify.add_argument("size", type=size_bytes)
    verify.add_argument("dump", type=Path)
    args = parser.parse_args()
    if args.command == "prepare":
        for size in args.sizes:
            prepare(size)
    else:
        check(args.size, args.dump)
