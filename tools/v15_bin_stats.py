"""Opcode counts over shader binaries dumped with debug.mesa.panvk.g2.dump.bin=1.

usage: python v15_bin_stats.py <dir> [stage]   (stage: 0 vertex, 4 fragment, 5 compute)
Each file is a 16-byte header (stage, size, work registers, FAU words) and the v15 code,
decoded with the driver's isa-v15.xml. Prints the most common instructions overall and the
largest shaders with their LD_PKA (UBO) counts.
"""
import collections
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent /
                       'driver/src/panfrost/compiler/bifrost/valhall'))
from va_v15_isa import ISA  # noqa: E402

isa = ISA(15)
cache = {}


def name(word):
    if word not in cache:
        try:
            e, _ = isa.decode(word)
            cache[word] = e.get('name') + ('.' + e.get('variant') if e.get('variant') else '')
        except ValueError:
            cache[word] = '?'
    return cache[word]


def main():
    directory = Path(sys.argv[1])
    stage = int(sys.argv[2]) if len(sys.argv) > 2 else None
    total = collections.Counter()
    rows = []
    for path in sorted(directory.glob('*.bin')):
        data = path.read_bytes()
        st, size, regs, fau = struct.unpack_from('<4I', data)
        if stage is not None and st != stage:
            continue
        words = struct.unpack_from(f'<{size // 8}Q', data, 16)
        ops = collections.Counter(name(w).split('.')[0] for w in words if w)
        total.update(ops)
        rows.append((sum(ops.values()), path.name, ops['LD_PKA'], ops['MOV'], regs, fau))
    n = sum(total.values()) or 1
    print(f'{len(rows)} shaders, {n} instructions')
    for op, c in total.most_common(45):
        print(f'  {op:22} {c:8} {100 * c / n:5.1f}%')
    print('largest: name instrs LD_PKA MOV regs fau')
    for r in sorted(rows, reverse=True)[:20]:
        print(f'  {r[1]:20} {r[0]:6} {r[2]:5} {r[3]:5} {r[4]:3} {r[5]:3}')


if __name__ == '__main__':
    main()
