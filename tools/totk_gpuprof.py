"""Summarise TOTKDroid GPU profiles (LARECOMP_GPUPROF_SLOW=1 or LARECOMP_GPUPROF_AT=<frame>).

usage: python tools/totk_gpuprof.py vendor=<game log> ours=<game log>
Per profiled frame: GPU time split into small passes (< 200k px), big passes, dispatches,
present and upscale, leaving out the last row of each submission (it runs until the next
submission starts, so it includes CPU-side idle). Also fits time = fixed + per-pixel cost over
single-draw passes.
"""
import re,collections,sys
def profiles(f):
    out=[];cur=None
    for l in open(f,errors='replace'):
        m=re.match(r'\[gpuprof\] (\d+) marks',l)
        if m: cur=[]; out.append((int(m[1]),cur)); continue
        m=re.match(r'\[gpuprof\]\s+([\d.]+) ms\s+[\d.]+%\s+(.*)',l)
        if m and cur is not None: cur.append((float(m[1]),m[2]))
    return out
def area(k):
    m=re.match(r'pass: \d+ color (\d+)x(\d+)',k)
    return int(m[1])*int(m[2]) if m else None
res={}
for name,f in [a.split('=',1) for a in sys.argv[1:]]:
    ps=[p for p in profiles(f) if p[0]>100]
    agg=collections.Counter(); n=0; pts=[]
    for marks,rows in ps:
        if marks>250: continue
        n+=1
        for i,(t,k) in enumerate(rows):
            tail = k.startswith('(sub') or (i+1<len(rows) and rows[i+1][1].startswith('(sub'))
            if tail: agg['tail']+=t; continue
            a=area(k)
            if a is not None:
                c='pass_small' if a<200000 else 'pass_big'
                pts.append((a,t,k))
            elif k.startswith('dispatch'): c='dispatch'
            elif k.startswith('present'): c='present'
            elif k.startswith('scene'): c='scene'
            else: c='other'
            agg[c]+=t; agg['busy']+=t
            agg['n_'+c]+=1
    print(name,'frames',n,' '.join('%s=%.2f'%(k,v/n) for k,v in sorted(agg.items())))
    res[name]=pts
    # linear fit time = a + b*pixels for 1-draw passes
    one=[(a,t) for a,t,k in pts if k.endswith(', 1 draws')]
    import statistics
    xs=[a for a,t in one]; ys=[t for a,t in one]
    mx=sum(xs)/len(xs); my=sum(ys)/len(ys)
    b=sum((x-mx)*(y-my) for x,y in zip(xs,ys))/sum((x-mx)**2 for x in xs)
    print('   1-draw passes n=%d fit: fixed=%.1f us, per-Mpix=%.3f ms; small(<20k px) median=%.1f us'%(len(one),(my-b*mx)*1000,b*1e6, statistics.median([t for a,t in one if a<20000])*1000))
