"""Shader core counters per pass, normalised to the core cycles of the pass: what holds a pass up.
usage: python tools/analysis/cntpasses.py <out.bin> <pprof log> [least share of the GPU time, %]
Reads the same files as cnttl.py and uses its matching of the two clocks."""
import io, sys, contextlib
argv = sys.argv[:]
least = float(argv[3]) if len(argv) > 3 else 1
sys.argv = argv[:3]
import cnttl as c
import numpy as np, collections, bisect
names = ('EXEC_CORE_ACTIVE COMPUTE_ACTIVE FRAG_ACTIVE EXEC_INSTR_FMA EXEC_INSTR_CVT EXEC_INSTR_SFU EXEC_ISSUE_SLOT_ANY '
         'EXEC_STARVE_ARITH EXEC_STARVE_ICACHE EXEC_CORE_OCCUPANCY_25 EXEC_CORE_OCCUPANCY_50 EXEC_CORE_OCCUPANCY_75 '
         'TEX_FILT_NUM_OPERATIONS TEX_DFCH_CLK_STALLED TEX_TFCH_CLK_STALLED TEX_TFCH_STARVED_PENDING_DATA_FETCH EXEC_MSG_STALLED_TEX '
         'LS_MEM_READ_FULL LS_MEM_READ_SHORT LS_MEM_WRITE_FULL LS_MEM_WRITE_SHORT EXEC_MSG_STALLED_LSC EXEC_MSG_STALLED_VARY '
         'BEATS_RD_LSC BEATS_RD_LSC_EXT BEATS_WR_LSC BEATS_RD_TEX BEATS_RD_TEX_EXT FRAG_WARPS COMPUTE_WARPS').split()
P = collections.defaultdict(lambda: np.zeros(len(names) + 2))
col = [c.N[n] for n in names]
base = c.d[:, [c.N['GPU_ACTIVE']] + col].astype(float)
for a, b, k in c.iv:
    if b <= c.S[0] or a >= c.E[-1]: continue
    i = max(0, bisect.bisect_right(c.S, a) - 1)
    while i < len(c.S) and c.S[i] < b:
        o = min(b, c.E[i]) - max(a, c.S[i])
        if o > 0:
            P[k][0] += o; P[k][1:] += o / (c.E[i] - c.S[i]) * base[i]
        i += 1
tot = sum(x[0] for x in P.values())
rows = [(k, x) for k, x in sorted(P.items(), key=lambda q: -q[1][0]) if 100 * x[0] / tot >= least]
print('\nshare of the time, then counts per 100 core cycles (GPU_ACTIVE x 16)')
for s in range(0, len(rows), 9):
    part = rows[s:s + 9]
    print('%-36s' % '' + ''.join('%12s' % k[-11:] for k, _ in part))
    print('%-36s' % 'time %' + ''.join('%12.1f' % (100 * x[0] / tot) for _, x in part))
    for i, n in enumerate(names):
        print('%-36s' % n + ''.join('%12.2f' % (100 * x[2 + i] / (16 * x[1])) for _, x in part))
