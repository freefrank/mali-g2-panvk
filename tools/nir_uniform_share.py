"""Share of ALU instructions in a printed NIR shader that depend only on constants, UBO loads and
push constants (what a per-draw preamble could take out of the per-pixel path).

usage: python nir_uniform_share.py <printed.nir>...   (MALI_G2_REPLAY_PRINT_NIR=1 replay_nir output)
"""
import re,sys,collections
def ana(path):
    U=set(); n=collections.Counter(); ops=collections.Counter()
    for l in open(path,encoding='utf-8',errors='replace'):
        m=re.match(r'\s+(?:con |div )?\d+(?:x\d+)?\s+%(\d+) = (@?\w+)(.*)',l)
        if not m: continue
        d,op,rest=int(m.group(1)),m.group(2),m.group(3)
        srcs=[int(x) for x in re.findall(r'%(\d+)',rest)]
        if op=='load_const': U.add(d); continue
        if op=='phi': n['phi']+=1; continue
        if op=='undefined': U.add(d); continue
        uni=all(s in U for s in srcs)
        if op.startswith('@'):
            if op in('@load_ubo','@load_push_constant','@load_global_constant'):
                n['uload_u' if uni else 'uload_v']+=1
                if uni: U.add(d)
            else: n['intr']+=1
            continue
        if uni: U.add(d); n['alu_u']+=1; ops[op]+=1
        else: n['alu_v']+=1
    return n,ops
tot=collections.Counter()
for p in sys.argv[1:]:
    n,ops=ana(p); tot.update(n)
    a=n['alu_u']+n['alu_v']
    print('%-28s alu=%5d uniform-only=%5d (%4.1f%%) uload=%d/%d  top:%s'%(p.split('/')[-1],a,n['alu_u'],100*n['alu_u']/max(a,1),n['uload_u'],n['uload_u']+n['uload_v'],dict(ops.most_common(6))))
a=tot['alu_u']+tot['alu_v']; print('TOTAL alu',a,'uniform-only',tot['alu_u'],'%.1f%%'%(100*tot['alu_u']/max(a,1)))
