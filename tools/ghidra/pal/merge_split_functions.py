"""Merge functions split in the middle: a PC-relative branch can't leave its function,
so if F branches into another mapped function G, F really spans both (and everything
between). Intermediate pieces that are real entries (jal targets, pointed-to, or named)
are kept as overlapping functions; the rest are dropped.
Usage: merge_split_functions.py <elf> <functions.csv> [--apply]"""
import csv,struct,sys,bisect
elf,path=sys.argv[1],sys.argv[2]; apply='--apply' in sys.argv
f=open(elf,'rb').read(); base=0x100000; off=0x180; size=0x2e0280; code_hi=0x38DA80
w=lambda a: struct.unpack_from('<I',f,off+a-base)[0]
def bt(a):
    x=w(a); op=x>>26; rt=(x>>16)&0x1f
    if op in (4,5,6,7,20,21,22,23) or (op==1 and rt in (0,1,2,3,16,17,18,19)):
        o=x&0xffff; o-=0x10000 if o&0x8000 else 0
        return a+4+o*4
rows=list(csv.DictReader(open(path))); hdr=list(rows[0].keys())
fs={int(r['Start'],16):r for r in rows}
words=set(w(a) for a in range(base,base+size,4))
jals=set(((w(a)&0x3ffffff)<<2) for a in range(base,code_hi,4) if w(a)>>26==3)
def is_entry(s):
    n=fs[s]['Name']
    return s in jals or s in words or not (n.startswith('FUN_') or n.startswith('thunk_FUN_'))
E=lambda s:int(fs[s]['End'],16)
changes=0; report=[]
for it in range(20):
    st=sorted(k for k in fs if k<code_hi); ch=False
    for s in st:
        if s not in fs: continue
        e=E(s)
        for a in range(s,e,4):
            t=bt(a)
            if t is None or s<=t<e: continue
            st2=sorted(fs); i=bisect.bisect_right(st2,t)-1
            if i<0: continue
            g=st2[i]
            if not (g<=t<E(g)): continue   # gap: fix_truncated_boundaries' job
            lo=min(s,g); hi=max(e,E(g))
            if hi-lo>0x10000: report.append((hex(s),hex(a),hex(t))); continue
            # find the function to own [lo,hi): the earliest start
            owner=lo
            for k in [k for k in st2 if lo<k<hi]:
                if is_entry(k): continue
                hi=max(hi,E(k)); del fs[k]
            fs[owner]['End']=f'0x{hi:08X}'; fs[owner]['Size']=str(hi-owner)
            changes+=1; ch=True
            break
    if not ch: break
print('merges',changes,'skipped(too far)',len(report),file=sys.stderr)
for r in report[:10]: print(r,file=sys.stderr)
if apply:
    with open(path,'w',newline='') as o:
        wr=csv.DictWriter(o,fieldnames=hdr,lineterminator='\n'); wr.writeheader(); wr.writerows(fs[k] for k in sorted(fs))
