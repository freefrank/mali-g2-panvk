"""Compare two counter_percore captures counter by counter, per frame.

usage: python counter_compare.py <layout.xml> <a.json> <fps_a> <b.json> <fps_b> [min_share]
Blocks are in counter_percore's order (GPU front-end, tiler, memory system, shader core, each
summed over instances). Prints each named counter per frame for both captures and b/a, sorted
by the per-frame difference, for counters above min_share (default 1%) of the larger side's
GPU_ACTIVE per frame.
"""
import json
import sys
import xml.etree.ElementTree as ET

ORDER = ['GPU Front-end', 'Tiler', 'Memory System', 'Shader Core']


def load(path, fps, names):
    data = json.load(open(path))
    totals = {}
    seconds = 0
    for sample in data['samples']:
        seconds += (sample['end'] - sample['start']) / 1e9
        for block_type, values in zip(ORDER, sample['blocks']):
            for index, name in names[block_type].items():
                if index < len(values):
                    key = f'{block_type[:6]}.{name}'
                    totals[key] = totals.get(key, 0) + values[index]
    frames = fps * seconds
    return {k: v / frames for k, v in totals.items()}, seconds


def main():
    layout, a_path, a_fps, b_path, b_fps = sys.argv[1:6]
    min_share = float(sys.argv[6]) if len(sys.argv) > 6 else 0.01
    names = {}
    for block in ET.parse(layout).getroot().findall('CounterBlock'):
        names[block.get('type')] = {int(c.get('index')): c.get('name')
                                    for c in block.findall('Counter')}
    a, a_s = load(a_path, float(a_fps), names)
    b, b_s = load(b_path, float(b_fps), names)
    active = max(a.get('GPU Fr.GPU_ACTIVE', 0), b.get('GPU Fr.GPU_ACTIVE', 0)) or 1
    print(f'per frame; a {a_s:.1f} s at {a_fps} fps, b {b_s:.1f} s at {b_fps} fps')
    rows = []
    for key in sorted(set(a) | set(b)):
        x, y = a.get(key, 0), b.get(key, 0)
        if max(x, y) < min_share * active:
            continue
        rows.append((y - x, key, x, y))
    for diff, key, x, y in sorted(rows, key=lambda r: -abs(r[0])):
        ratio = f'{y / x:6.2f}' if x else '   inf'
        print(f'{key:48} {x:14.0f} {y:14.0f} {ratio}')


if __name__ == '__main__':
    main()
