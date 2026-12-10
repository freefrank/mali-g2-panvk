"""Disassemble v15 shader code: a debug.mesa.panvk.g2.dump.bin file (16-byte header, then code)
or every shader found in a libtrace_ioctl capture directory (as v15_trace_shaders.py finds them).

usage: python v15_disasm.py <file.bin | dir> [min_words] [-v]   (-v prints every field)
Source operands: 0-63 register, +128 last use, 256+ FAU word (448 is constant zero, 480+ special).
"""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent /
                       'driver/src/panfrost/compiler/bifrost/valhall'))
from va_v15_isa import ISA  # noqa: E402

isa = ISA(15)
BRIEF = '-v' not in sys.argv
KEEP = {'flow', 'cmpf', 'staging_register_index', 'sr_count', 'offset', 'imm', 'constant', 'lane0', 'not', 'combine', 'widen0', 'dest_width', 'result_type', 'message_slot_index'}


def dec(word):
    try:
        e, f = isa.decode(word)
        return e.get('name') + ('.' + e.get('variant') if e.get('variant') else ''), f, e.get('exec_unit')
    except Exception:
        return None


def show(words, title):
    print(f'== {title}: {len(words)} words')
    for i, w in enumerate(words):
        d = dec(w)
        if d is None:
            print(f'{i:4}  {w:016x}  ?')
            continue
        name, f, unit = d
        if BRIEF:
            def src(n):
                v = f.get(f'src{n}_lo')
                if v is None:
                    return None
                v |= f.get(f'src{n}_hi', 0) << 8
                if v >= 256:
                    return f'u{v - 256}'
                return f'r{v & 63}' + ('!' if v & 128 else '')
            ops = [x for x in (src(0), src(1), src(2), src(3)) if x]
            d = f.get('dest_register_index')
            extra = ' '.join(f'{k}={v}' for k, v in f.items() if k in KEEP and v)
            print(f'{i:4}  {unit or "":4} {name:20} ' + (f'r{d} <- ' if d is not None else '      ') + ', '.join(ops) + '  ' + extra)
        else:
            print(f'{i:4}  {unit or "":4} {name:24} ' + ' '.join(f'{k}={v}' for k, v in f.items()))


def main():
    target = Path(sys.argv[1])
    least = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2] != '-v' else 4
    if target.is_file():
        data = target.read_bytes()
        stage, size, regs, fau = struct.unpack_from('<4I', data)
        words = struct.unpack_from(f'<{size // 8}Q', data, 16)
        while words and words[-1] == 0:
            words = words[:-1]
        show(words, f'{target.name} stage={stage} regs={regs} fau={fau}')
        return
    seen = set()
    for path in sorted(target.rglob('*.bin')):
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
            if (start * 8) % 64 or len(run) < least or run in seen:
                continue
            if not any(dec(w)[2] == 'msg' for w in run):
                continue
            seen.add(run)
            show(run, f'{path.name}+{start * 8:#x}')


main()
