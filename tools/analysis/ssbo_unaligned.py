"""Check a vulkan_csrun dump of shaders/ssbo_unaligned.comp, 32 groups, max 0x7fffffff.
usage: ssbo_unaligned.py <dump> <offset1> <range1> <offset2> <range2>     bytes, as CSRUN_OFFSET<b> and CSRUN_RANGE<b>
Counts wrong words, and says what became of the words inside the buffer when the access went over its end."""
import struct
import sys

W, M, MAX = 1 << 20, 0xffffffff, 0x7fffffff


def word(b, i):
    x = ((b + 1) * 0x9e3779b9 & M) ^ (i * 0x85ebca6b & M)
    x ^= x >> 15; x = x * 0x2c1b3c6d & M; x ^= x >> 12; x = x * 0x297a2d39 & M; x ^= x >> 15
    return x % MAX


def main():
    out = struct.unpack("<%dI" % (3 * W), open(sys.argv[1], "rb").read())
    if all(out[i] == word(1, i) for i in range(64)):  # the dump has the bindings in the order of their first use
        out = out[W:2 * W] + out[:W] + out[2 * W:]
    off1, size1, off2, size2 = (int(x, 0) // 4 for x in sys.argv[2:6])
    bad = lost = kept = outside = 0
    for i in range(2048):
        pos = 0
        for n in (4, 3, 2):
            for j in range(n):
                got, at = out[i * 9 + pos + j], i + j
                if at >= size1:
                    outside += got != 0
                elif i + n > size1:
                    if got == word(1, off1 + at): kept += 1
                    elif got == 0: lost += 1
                    else: bad += 1
                else:
                    bad += got != word(1, off1 + at)
            pos += n
    print(f"loads: wrong {bad}, past the end not zero {outside}, over the end: kept {kept} lost {lost}")
    bad = lost = kept = outside = 0
    for at in range(-off2, 2048 * 7 + 64):
        i, r = divmod(at, 7)
        inside = 0 <= at < size2 and i < 2048 and r != 6
        last = i * 7 + (3 if r < 4 else 5)
        got, old = out[2 * W + off2 + at], word(2, off2 + at)
        if not inside:
            outside += got != old
        elif got == at ^ 0xa5000000:
            kept += last >= size2
        elif got == old and last >= size2: lost += 1
        else: bad += 1
    print(f"stores: wrong {bad}, changed elsewhere {outside}, over the end: kept {kept} lost {lost}")


if __name__ == "__main__":
    main()
