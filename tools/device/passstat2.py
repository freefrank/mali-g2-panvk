"""Per render-pass kind (area, ops, formats) from a panvk G2 diagnostics log: passes, draws/pass,
verts/pass and the fragment shader sets (bytes:regs, up to 4 per pass) used with that kind."""
import collections, re, sys
n = collections.Counter(); d = collections.Counter(); v = collections.Counter()
fs = collections.defaultdict(collections.Counter)
cur = None
for line in open(sys.argv[1], errors='replace'):
    line = re.sub(r'^PANVK_G2_V1 \S+ \S+ \S+ ', '', line.rstrip())
    if line.startswith('pass '):
        cur = re.sub(r' flags=\S+', '', line[5:])
    elif line.startswith('endpass ') and cur:
        kv = dict(x.split('=', 1) for x in line.split()[1:] if '=' in x)
        n[cur] += 1; d[cur] += int(kv.get('draws', 0)); v[cur] += int(kv.get('verts', 0))
        fs[cur][kv.get('fs', '?')] += 1
        cur = None
for k, c in n.most_common():
    print('%6d draws/p=%.1f verts/p=%.0f %s' % (c, d[k] / c, v[k] / c, k))
    for f, m in fs[k].most_common(6):
        print('          %6d fs %s' % (m, f))
