"""Compare direct TLS accesses and independently validate their waits in v15 code.

Run self-tests without arguments, or compare two v15 binaries. The default
input format is PANVK_G2_DUMP_BIN. Pass --raw for replay_nir binaries.
Use --compacted-size BYTES when only the direct scalar TLS offsets may change.
Use --scan-reverse with one binary to find exclusively reversed scalar TLS pairs.
Only direct TLS ordering is checked. Arbitrary pointer aliasing, operand register
hazards and divergent execution outside the logical CFG require other checks.
"""
import argparse
import collections
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "driver/src/panfrost/compiler/bifrost/valhall"))
from va_v15_isa import ISA


def binary(path, raw=False):
    data = Path(path).read_bytes()
    if not raw:
        if len(data) < 16 or struct.unpack_from("<I", data, 4)[0] != len(data) - 16:
            raise ValueError("Invalid dump header. Use --raw for replay_nir output.")
        data = data[16:]
    if not data or len(data) % 8:
        raise ValueError("Expected nonempty 64-bit instruction words")
    return data


def load_code(path, raw=False):
    data = binary(path, raw)
    isa = ISA(15)
    code = []
    for (word,) in struct.iter_unpack("<Q", data):
        if word == 0:
            code.append(("PAD", "", {"flow": 0}))
            continue
        try:
            op, fields = isa.decode(word)
            code.append((op.get("name"), op.get("variant", ""), fields))
        except ValueError:
            code.append(("UNKNOWN", "", {"flow": (word >> 58) & 15}))
    return code


def direct_tls(ins):
    name, variant, fields = ins
    if name not in ("LOAD", "STORE"):
        return None
    if fields.get("src0") != 482 or fields.get("fau_page_index") != 1:
        return None
    bits = int(variant.removeprefix("i"))
    if bits % 32:
        raise ValueError("The word-level comparison needs 32-bit TLS accesses")
    return name, fields["offset"], fields["offset"] + bits // 8, fields["staging_register_index"]


def expanded_accesses(code):
    out = []
    for ins in code:
        access = direct_tls(ins)
        if access:
            name, start, end, reg = access
            out.extend((name, offset, reg + (offset - start) // 4)
                       for offset in range(start, end, 4))
    return out


def check_compaction(before, after, original, candidate, size):
    """Only a scalar TLS offset may change. Check for aliases even with wide accesses."""
    if (size < 0 or size % 16 or len(before) != len(after)
            or len(original) != len(candidate) or len(original) != len(before) * 8):
        raise ValueError("Invalid TLS size or changed program length")
    mapping, inverse = {}, {}
    for pc, (left, right) in enumerate(zip(before, after)):
        a = direct_tls(left)
        b = direct_tls(right)
        delta = (struct.unpack_from("<Q", original, pc * 8)[0] ^
                 struct.unpack_from("<Q", candidate, pc * 8)[0])
        if a is None or b is None:
            if a != b or delta:
                raise ValueError(f"Non-TLS instruction changed at {pc}")
            continue
        op, lo, hi, reg = a
        new_op, start, end, new_reg = b
        if (op, hi - lo, reg) != (new_op, end - start, new_reg):
            raise ValueError(f"Access changed at {pc}")
        if lo < 0 or start < 0 or end > size:
            raise ValueError(f"TLS out of bounds at {pc}")
        # The signed byte offset occupies bits 8..23 in v15 LOAD/STORE.i32.
        if delta != ((lo ^ start) << 8) or (hi - lo != 4 and delta):
            raise ValueError(f"Unexpected encoding change at {pc}")
        for i in range(0, hi - lo, 4):
            if (mapping.setdefault(lo + i, start + i) != start + i or
                    inverse.setdefault(start + i, lo + i) != lo + i):
                raise ValueError(f"Inconsistent or aliased TLS word at {pc}")
    return mapping


def check_widths(code):
    violations = []
    for pc, ins in enumerate(code):
        access = direct_tls(ins)
        if access is None:
            continue
        _, start, end, reg = access
        words = (end - start) // 4
        if start % 4 or start // 16 != (end - 1) // 16 or reg + words > 64:
            violations.append((pc, start, end, reg))
        if words > 1 and reg % 2:
            violations.append((pc, "unaligned staging register", reg))
        if ins[2].get("sr_count") != words:
            violations.append((pc, "staging count", ins[2].get("sr_count"), words))
    return violations


def scan_reverse_pairs(code):
    """Find direct 8-byte slots with one reversed store pair and only paired loads.

    This screens instruction shapes. It does not establish indirect aliasing,
    register hazards or the correctness of an eventual rewrite.
    Unknown instructions or sub-word direct TLS exclude the whole program.
    """
    targets = set()
    slots = collections.defaultdict(list)
    for pc, ins in enumerate(code):
        if ins[0] == "UNKNOWN":
            return []
        if ins[0] == "BRANCH":
            offset = ins[2]["offset"]
            target = pc + 1 + offset // 8
            if offset % 8 or not 0 <= target < len(code):
                raise ValueError(f"Invalid branch target at {pc}")
            targets.add(target)
        try:
            access = direct_tls(ins)
        except ValueError:
            # Sub-word TLS accesses can alias a candidate scalar slot.
            return []
        if access is not None:
            _, start, end, _ = access
            for base in range(start // 8 * 8, end, 8):
                slots[base].append((pc, access))

    candidates = []
    for base, accesses in sorted(slots.items()):
        if (base < 0 or len(accesses) < 4 or len(accesses) % 2 or
                sum(access[0] == "STORE" for _, access in accesses) != 2):
            continue
        pairs = []
        for left, right in zip(accesses[::2], accesses[1::2]):
            first, last = left[0], right[0]
            low, high = sorted((left[1], right[1]), key=lambda access: access[1])
            op, start, end, reg = low
            other_op, high_start, high_end, other_reg = high
            if (last != first + 1 or last in targets or
                    code[first][2].get("flow") == 15 or op != other_op or
                    (start, end, high_start, high_end) != (base, base + 4, base + 4, base + 8) or
                    other_reg % 2 or not 0 <= other_reg < 63 or reg != other_reg + 1 or
                    any(code[pc][2].get("sr_count") != 1 for pc in (first, last)) or
                    code[first][2].get("access", 0) != code[last][2].get("access", 0)):
                break
            pairs.append(dict(op=op, pcs=[first, last], register=other_reg))
        else:
            candidates.append(dict(offset=base, pairs=pairs))
    return candidates


def successors(code, i):
    name, _, f = code[i]
    if name == "PAD" or f.get("flow") == 15:
        return []
    if name == "BRANCH":
        target = i + 1 + f["offset"] // 8
        if f["offset"] % 8 or not 0 <= target < len(code):
            raise ValueError(f"Invalid branch target at {i}")
        if f.get("src0") == 448 and f.get("combine", 0) == 0:
            return [target] if f.get("not") else ([i + 1] if i + 1 < len(code) else [])
        return list({target, i + 1} - {len(code)})
    return [i + 1] if i + 1 < len(code) else []


def check_waits(code):
    # An outstanding access is (start, end, writes, original PC). Sets union
    # across CFG joins. Every wait removes all tracked accesses in that slot.
    states = {0: (frozenset(), frozenset(), frozenset())}
    pending = collections.deque([0])
    violations = set()
    while pending:
        pc = pending.popleft()
        state = [set(s) for s in states[pc]]
        access = direct_tls(code[pc])
        if access:
            name, start, end, _ = access
            for slot, accesses in enumerate(state):
                for lo, hi, write, previous in accesses:
                    if max(lo, start) < min(hi, end) and (write or name == "STORE"):
                        violations.add((previous, pc, slot, (lo, hi), (start, end)))
            slot = code[pc][2]["message_slot_index"]
            state[slot].add((start, end, name == "STORE", pc))
        flow = code[pc][2].get("flow", 0)
        wait = flow if 1 <= flow <= 7 else 7 if flow in (8, 9) else 0
        for slot in range(3):
            if wait & (1 << slot):
                state[slot].clear()
        out = tuple(frozenset(s) for s in state)
        for nxt in successors(code, pc):
            old = states.get(nxt)
            merged = out if old is None else tuple(a | b for a, b in zip(old, out))
            if old != merged:
                states[nxt] = merged
                pending.append(nxt)
    return sorted(violations), len(states)


def self_test():
    def tls(name, width, offset, reg, slot, flow=0):
        return name, f"i{width}", dict(src0=482, fau_page_index=1, offset=offset,
                                      staging_register_index=reg, sr_count=width // 32,
                                      message_slot_index=slot, flow=flow)
    end = ("NOP", "", {"flow": 15})
    store = tls("STORE", 64, 0, 4, 0)
    load = tls("LOAD", 32, 4, 9, 1)
    assert check_waits([store, load, end])[0]
    assert not check_waits([store, ("NOP", "", {"flow": 1}), load, end])[0]
    assert not check_waits([store, tls("LOAD", 32, 8, 9, 1), end])[0]
    assert not check_waits([tls("LOAD", 64, 0, 4, 0), load, end])[0]
    assert check_waits([tls("LOAD", 64, 0, 4, 0), tls("STORE", 32, 4, 9, 1), end])[0]
    branch = ("BRANCH", "", dict(offset=8, src0=1, combine=0, flow=0))
    assert check_waits([store, branch, ("NOP", "", {"flow": 1}), load, end])[0]
    assert expanded_accesses([store]) == expanded_accesses([
        tls("STORE", 32, 0, 4, 0), tls("STORE", 32, 4, 5, 1)])
    assert expanded_accesses([store]) != expanded_accesses([
        tls("STORE", 32, 0, 4, 0), tls("STORE", 32, 4, 6, 1)])
    assert not check_widths([tls("STORE", 128, 16, 60, 0)])
    assert check_widths([tls("STORE", 64, 12, 4, 0)])
    assert check_widths([tls("STORE", 128, 0, 61, 0)])
    assert check_widths([tls("STORE", 96, 0, 3, 0)])
    assert check_widths([tls("LOAD", 64, 0, 5, 0)])
    assert not check_widths([tls("LOAD", 32, 0, 5, 0)])
    assert not check_waits([tls("STORE", 32, 0, 4, 0), tls("LOAD", 32, 4, 8, 1), end])[0]
    assert check_waits([tls("STORE", 32, 0, 4, 0), tls("STORE", 32, 0, 8, 1), end])[0]
    assert not check_waits([store, ("NOP", "", {"flow": 9}), load, end])[0]
    assert check_waits([store, load, ("NOP", "", {"flow": 1}), end])[0]
    print("18 TLS comparison, boundary and dependency cases passed")
    def compact(old, new, size=16, extra=0):
        def encode(seq):
            return b"".join(struct.pack("<Q", i[2]["offset"] << 8) for i in seq)
        modified = bytearray(encode(new))
        modified[0] ^= extra
        return check_compaction(old, new, encode(old), modified, size)

    high = tls("LOAD", 32, 32, 9, 1)
    low = tls("LOAD", 32, 8, 9, 1)
    assert compact([store, high], [store, low]) == {0: 0, 4: 4, 32: 8}
    assert compact([tls("LOAD", 32, 252, 9, 1)], [low]) == {252: 8}
    assert check_compaction([end], [end], bytes(8), bytes(8), 0) == {}
    for case in (([store, high], [store, load]), ([high, high], [low, load]),
                 ([high], [high]), ([high], [low], 16, 1),
                 ([store], [tls("STORE", 64, 8, 4, 0)])):
        try:
            compact(*case)
        except ValueError:
            continue
        raise AssertionError(case)
    print("8 TLS compaction cases passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", nargs="?", type=Path)
    parser.add_argument("candidate", nargs="?", type=Path)
    parser.add_argument("--raw", action="store_true")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--compacted-size", type=int, help="verify a TLS remap into this many bytes")
    modes.add_argument("--scan-reverse", action="store_true",
                       help="screen one binary for exclusively reversed scalar TLS pairs")
    args = parser.parse_args()
    if args.compacted_size is not None and not args.candidate:
        parser.error("--compacted-size requires two binaries")
    if args.scan_reverse:
        if args.baseline is None or args.candidate is not None:
            parser.error("--scan-reverse requires exactly one binary")
        code = load_code(args.baseline, args.raw)
        print(json.dumps(dict(result=str(args.baseline), code_words=len(code),
                              unknown=sum(i[0] == "UNKNOWN" for i in code),
                              reverse_tls_candidates=scan_reverse_pairs(code)), indent=2))
        return
    if args.baseline is None:
        self_test()
        return
    results = []
    codes = []
    for path in (args.baseline, args.candidate or args.baseline):
        code = load_code(path, args.raw)
        violations, visited = check_waits(code)
        out = dict(result=str(path), code_words=len(code), reachable=visited,
                   unknown=sum(i[0] == "UNKNOWN" for i in code),
                   direct_tls_messages=sum(direct_tls(i) is not None for i in code),
                   scalar_accesses=len(expanded_accesses(code)), violations=violations,
                   width_violations=check_widths(code))
        results.append(out)
        codes.append(code)
    same = expanded_accesses(codes[0]) == expanded_accesses(codes[1])
    report = dict(expanded_tls_equal=same, checks=results)
    if args.compacted_size is not None:
        report["tls_remap"] = check_compaction(*codes, binary(args.baseline, args.raw),
                                               binary(args.candidate, args.raw), args.compacted_size)
    print(json.dumps(report, indent=2))
    if (not same and args.compacted_size is None) or any(
            r["violations"] or r["width_violations"] for r in results):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
