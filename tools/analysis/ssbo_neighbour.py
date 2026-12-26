"""Check a vulkan_csrun dump of shaders/ssbo_neighbour.comp, 32 groups, max 0x7fffffff.
usage: ssbo_neighbour.py <dump> <offset1> <range1>     bytes, as CSRUN_OFFSET1 and CSRUN_RANGE1, the range a multiple of 28"""
import struct
import sys

from ssbo_unaligned import M, W, word

raw = open(sys.argv[1], "rb").read()
out = struct.unpack("<%dI" % (len(raw) // 4), raw)
off, size = (int(x, 0) // 4 for x in sys.argv[2:4])
if all(out[i] == word(1, i) for i in range(64)):
    out = out[W:2 * W] + out[:W] + out[2 * W:]
get = lambda at: word(1, off + (at & M)) if (at & M) < size else 0
n = size // 7
bad = [0] * 8
for i in range(2048):
    k = i % (n + 2)
    want = [get(k * 7 - 1), get(k * 7)] * 2 + [get((n - k) * 7 + 6), get((n - k) * 7 + 7), get(k * 7 + 3), get(k * 7 + 4)]
    for c in range(8):
        bad[c] += out[i * 8 + c] != want[c]
print("wrong", sum(bad), bad)
