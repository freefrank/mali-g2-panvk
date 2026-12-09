"""Find v15 shader code in memory dumps and summarise how it uses registers and FAU.

usage: python v15_trace_shaders.py <dir> [<dir> ...]
Each directory is searched recursively for *.bin (a libtrace_ioctl capture of the vendor
driver, see HANDOFF "vendor 命令流", or a debug.mesa.panvk.g2.dump.bin directory). A shader is
a run of words that all decode with isa-v15.xml, starts on a 64-byte boundary and contains a
message instruction. Prints: the first instruction of each shader, the registers BLEND and
ATEST read, CSEL variants, and how many non-message instructions read two uniform slots, three
FAU words, or zero next to two other FAU words.

Source operands: 0-63 register, +128 last use, 256+ FAU word (448 is constant zero, 480+ special).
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


def dec(word):
    if word not in cache:
        try:
            e, f = isa.decode(word)
            name = e.get('name') + ('.' + e.get('variant') if e.get('variant') else '')
            cache[word] = (name, f, e.get('exec_unit'))
        except Exception:
            cache[word] = None
    return cache[word]


def main():
    seen = set()
    count = collections.Counter()
    first = collections.Counter()
    ends = collections.Counter()
    ops = collections.Counter()
    for directory in sys.argv[1:]:
        for path in sorted(Path(directory).rglob('*.bin')):
            data = path.read_bytes()
            if len(data) > (4 << 20) or len(data) < 64:
                continue
            n = len(data) // 8
            words = struct.unpack_from(f'<{n}Q', data)
            i = 0
            while i < n:
                if words[i] == 0 or dec(words[i]) is None:
                    i += 1
                    continue
                j = i
                while j < n and words[j] != 0 and dec(words[j]) is not None:
                    j += 1
                run = words[i:j]
                start = i
                i = j + 1
                if (start * 8) % 64 or len(run) < 4 or run in seen:
                    continue
                if not any(dec(w)[2] == 'msg' for w in run):
                    continue
                seen.add(run)
                count['shaders'] += 1
                name, f, _ = dec(run[0])
                low = ' '.join(f'{k}=r{v}' for k, v in f.items()
                               if k.startswith('src') and '_' not in k and v < 5)
                first[f'{name} {low}'.strip()] += 1
                for w in run:
                    name, f, unit = dec(w)
                    count['instructions'] += 1
                    ops[name.split('.')[0]] += 1
                    srcs = [v for k, v in f.items() if k.startswith('src') and '_' not in k]
                    fau = [v for v in srcs if v >= 256]
                    slots = {(v - 256) >> 1 for v in fau if v < 448}
                    nonzero = {v for v in fau if v != 448}
                    if name == 'BLEND':
                        ends[f"BLEND coverage src2={f.get('src2')} colour sr={f.get('staging_register_index')}"] += 1
                    if name == 'ATEST':
                        ends[f"ATEST coverage src0={f.get('src0')} sr={f.get('staging_register_index')}"] += 1
                    if name.startswith('CSEL'):
                        count[f"{name} cmpf={f.get('cmpf')}"] += 1
                    if unit == 'msg' or not fau:
                        continue
                    count['non-message instructions reading FAU'] += 1
                    if len(slots) >= 2:
                        count['  two or more uniform slots'] += 1
                    if len(nonzero) >= 3:
                        count['  three or more FAU words'] += 1
                    if 448 in fau and len(nonzero) >= 2:
                        count['  zero plus two FAU words'] += 1
    for key, value in sorted(count.items()):
        print(f'{value:8}  {key}')
    print('first instruction:', first.most_common(8))
    print('coverage readers:', ends.most_common(8))
    print('opcodes:', ops.most_common(20))


if __name__ == '__main__':
    main()
