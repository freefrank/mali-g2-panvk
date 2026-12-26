"""The full vulkan_csrun buffer digest for shaders/wls_offset.comp, 32 groups."""
import hashlib
import struct

M = 0xffffffff


def reference():
    buf = bytearray(4 * 1024**2)
    for group in range(32):
        s = [((group * 32 + lane + 7) * 2654435769) & M for lane in range(32)]
        d = []
        for lane in range(32):
            peer = p = (lane + 13) & 31
            acc = 0
            for i in range(1 + (lane & 3)):
                acc = (acc * 31 + s[p] + 3) & M
                if (lane + i) & 1:
                    acc ^= (s[p] + s[p] * 5) & M
                p = (peer + i + 1) & 31
            d.append(acc)
        total = [s[i] + sum(lane + 1 for lane in range(32) if lane & 3 == i) for i in range(4)]
        for lane in range(32):
            x = s[(lane + 13) & 31]
            a = x + (x ^ 0x5bd1e995) * 3 & M
            b = (x * 5 & M) ^ (~x & M)
            c = [x ^ (~x & M), (x + 1 & M) ^ (x >> 3), (x * 3 & M) ^ (x - 5 & M), x ^ 9 ^ (x * 7 & M)]
            e = total[(lane + 1) & 3] + d[lane] & M
            struct.pack_into("<4I", buf, 16 * (group * 32 + lane),
                             a ^ c[0], b + c[1] & M, d[lane] ^ c[2], e ^ c[3])
    return buf


if __name__ == "__main__":
    print(hashlib.sha256(reference()).hexdigest())
