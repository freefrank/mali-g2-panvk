"""Check a vulkan_csrun dump of shaders/ssbo_atomic64.comp, 32 groups, max 0.
usage: ssbo_atomic64.py <dump> <offset1>     bytes, as CSRUN_OFFSET1. Right on v15 when it is a multiple of 8, wrong at 4 mod 8.
       ssbo_atomic64.py selftest"""
import struct
import sys

N, K, WORDS = 2048, 0x100000001, 1 << 20


def check(out, off):
    # The dump has the bindings in the order of the variables in the module: 0 = results, 1 = the buffer under test.
    u64 = lambda byte: struct.unpack_from("<Q", out, WORDS * 4 + off + byte)[0]
    res = struct.unpack_from("<%dQ" % (3 * N), out, 0)
    bad = []
    for j in (0, 1):  # atomicAdd: N/2 additions each, every return value once
        got = sorted(res[i * 3] for i in range(j, N, 2))
        if u64(j * 8) != N // 2 * K:
            bad.append("sum %d is %#x, not %#x" % (j, u64(j * 8), N // 2 * K))
        if got != [n * K for n in range(N // 2)]:
            bad.append("add returned %d values that no order gives" % len(set(got) ^ {n * K for n in range(N // 2)}))
    seen = sorted([res[i * 3 + 1] for i in range(N)] + [u64(16)])  # atomicExchange: a permutation of 0 and all written
    if seen != sorted([0] + [i * K for i in range(N)]):
        bad.append("exchange lost or tore values")
    lost = sum(u64(24 + i * 8) != i * K or res[i * 3 + 2] != 0 for i in range(N))
    if lost:
        bad.append("compare-swap wrong for %d of %d" % (lost, N))
    if off and any(out[WORDS * 4:WORDS * 4 + off]) or any(out[WORDS * 4 + off + 24 + N * 8:WORDS * 8]):
        bad.append("wrote outside the elements")
    return bad


def model(off, tear):  # what a correct (or tearing) device leaves, to test this script
    import random
    mem, res = bytearray(WORDS * 8), [0] * (3 * N)
    c = [0] * (3 + N)
    order = list(range(N))
    random.shuffle(order)
    for i in order:
        res[i * 3], c[i & 1] = c[i & 1], c[i & 1] + (K if not (tear and i == 7) else 1)
        res[i * 3 + 1], c[2] = c[2], i * K
        c[3 + i] = i * K
    struct.pack_into("<%dQ" % (3 * N), mem, 0, *res)
    struct.pack_into("<%dQ" % (3 + N), mem, WORDS * 4 + off, *c)
    return bytes(mem)


if __name__ == "__main__":
    if sys.argv[1] == "selftest":
        print(check(model(60, False), 60), check(model(60, True), 60), check(model(4, False), 0))
    else:
        out = open(sys.argv[1], "rb").read()
        print("; ".join(check(out, int(sys.argv[2], 0))) or "right")
