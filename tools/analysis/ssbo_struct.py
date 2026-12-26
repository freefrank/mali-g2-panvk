"""Check a vulkan_csrun dump of shaders/ssbo_struct.comp, 32 groups, max 0x7fffffff.
usage: ssbo_struct.py <dump> <offset1> <range1> <offset2> <range2>     bytes, as CSRUN_OFFSET<b> and CSRUN_RANGE<b>
The range of binding 1 has to be a multiple of 116, 20 and 32 bytes (18560), that of binding 2 one of 20."""
import struct
import sys

from ssbo_unaligned import M, W, word


def main():
    out = struct.unpack("<%dI" % (3 * W), open(sys.argv[1], "rb").read())
    off1, size1, off2, size2 = (int(x, 0) // 4 for x in sys.argv[2:6])
    if all(out[i] == word(1, i) for i in range(64)):
        out = out[W:2 * W] + out[:W] + out[2 * W:]
    get = lambda at: word(1, off1 + at) if at < size1 else 0
    bad = past = 0
    for i in range(2048):
        def pick(n):
            return 0x01000000 + i if i & 63 == 63 else n + (i >> 3) if i & 7 == 7 else i * 37 % n
        nl, nf, ne = size1 // 29, size1 // 5, size1 // 8
        k = pick(nl) * 29
        want = [get(k + j) for j in (0, 1, 2, 3, 7, 12)]
        for c in range(4):
            x = 0
            for r in range(4):
                x = (x * 31 + get(k + 13 + r * 4 + c)) & M
            want.append(x)
        f = [get(pick(nf) * 5 + j) for j in range(5)]
        want += [(f[0] * 3 + f[4]) & M, f[1] ^ (f[2] * 5 & M) ^ (f[3] * 7 & M)]
        e = [get(pick(ne) * 8 + j) for j in range(8)]
        want += [e[0] ^ (e[3] * 3 & M), e[5] ^ (e[6] * 3 & M) ^ (e[7] * 5 & M), (e[1] + e[4]) & M, nl ^ nf << 8 ^ ne << 16]
        wrong = sum(a != b for a, b in zip(out[i * 16:i * 16 + 16], want))
        bad += wrong
        past += wrong if i & 7 == 7 else 0
    print(f"loads: wrong {bad}, of these past the end {past}")
    bad = 0
    want = {}
    for i in range(2048):
        if i & 7 != 7 and i * 5 + 5 <= size2:
            for j, v in ((0, 0), (1, 1), (2, 2), (4, 4)):
                want[off2 + i * 5 + j] = i ^ 0xa5000000 ^ v << 20
    for at in range(off2 + 2048 * 10 + 64):
        bad += out[2 * W + at] != want.get(at, word(2, at))
    print(f"stores: wrong {bad}")


if __name__ == "__main__":
    main()
