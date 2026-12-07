"""Find every RUN_FRAGMENT2 in a libtrace_ioctl capture and print the fragment registers set
before it and the render target descriptor they point to.

The queue kick address is not always where the command stream starts (the ring buffer wraps),
so this scans the small (< 1 MiB) mappings for the RUN_FRAGMENT2 opcode (14) and walks back
over MOVE32/MOVE48 to recover the registers.

usage: python trace_fragment.py <trace dir> [kick]
"""
import json
import struct
import sys
from pathlib import Path

REGS32 = {5: 'FLAGS_3', 28: 'BBOX_MIN', 29: 'BBOX_MAX', 30: 'FRAME_SIZE', 32: 'FLAGS_0',
          33: 'FLAGS_1', 34: 'FLAGS_2', 35: 'Z_CLEAR', 42: 'FRAME_ARG'}
REGS64 = {2: 'TEM', 36: 'TILER', 38: 'RTD', 40: 'DBD', 44: 'SAMPLE_POS', 46: 'FRAME_DCD'}


def load(directory, kick):
    maps = [json.loads(l) for l in (directory / f'kick-{kick}-maps.jsonl').read_text().splitlines()]
    blobs = {}

    def read(address, size):
        for m in maps:
            start = int(m['start'], 16)
            if start <= address and address + size <= start + m['copied']:
                if m['index'] not in blobs:
                    blobs[m['index']] = (directory / f"kick-{kick}-map-{m['index']}.bin").read_bytes()
                return blobs[m['index']][address - start:address - start + size]
        return None

    return maps, read


def main():
    directory = Path(sys.argv[1])
    kicks = [int(sys.argv[2])] if len(sys.argv) > 2 else sorted(
        int(p.name.split('-')[1]) for p in directory.glob('kick-*-maps.jsonl'))
    seen = set()
    for kick in kicks:
        maps, read = load(directory, kick)
        for m in maps:
            if m['copied'] >= 1 << 20:
                continue
            data = read(int(m['start'], 16), m['copied'])
            if not data:
                continue
            words = struct.unpack(f'<{len(data) // 8}Q', data[:len(data) // 8 * 8])
            for i, w in enumerate(words):
                if w >> 56 != 14 or (w & ((1 << 56) - 1)) >= 1 << 40:
                    continue
                regs = {}
                for j in range(i - 1, max(-1, i - 256), -1):
                    x = words[j]
                    op, reg = x >> 56, (x >> 48) & 255
                    if op == 2 and reg in REGS32 and reg not in regs:
                        regs[reg] = x & 0xffffffff
                    elif op == 1 and reg in REGS64 and reg not in regs:
                        regs[reg] = x & ((1 << 48) - 1)
                    elif op == 14:
                        break
                key = tuple(sorted(regs.items()))
                if key in seen:
                    continue
                seen.add(key)
                address = int(m['start'], 16) + 8 * i
                print(f'kick {kick} RUN_FRAGMENT2 at {address:#x} ({w:#018x})')
                for reg, name in sorted(REGS32.items()):
                    if reg in regs:
                        print(f'  {name:10} {regs[reg]:#010x}')
                for reg, name in sorted(REGS64.items()):
                    if reg in regs:
                        print(f'  {name:10} {regs[reg]:#x}')
                if regs.get(38):
                    rt = read(regs[38] & ~63, 64)
                    print('  RT         ' + (' '.join(f'{x:08x}' for x in struct.unpack('<16I', rt))
                                             if rt else 'not captured'))


if __name__ == '__main__':
    main()
