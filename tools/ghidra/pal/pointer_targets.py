"""Carve/split functions that are only reached through pointers stored in the ELF.
Entry evidence required: previous code ends (jr ra / j + delay slot, nop padding allowed),
or a stack-frame prologue, or the pointer is exactly at the end of the previous function.
Usage: pointer_targets.py <elf> <functions.csv> [--apply]"""
import csv,struct,sys,bisect
elf,path=sys.argv[1],sys.argv[2]; apply='--apply' in sys.argv
f=open(elf,'rb').read()
# Image layout: the PAL main ELF (code ends at 0x38DA80, data follows), or an
# overlay ELF from build/overlays (first PT_LOAD is .text, .data follows it).
def _layout(f):
    ph,=struct.unpack_from('<I',f,0x1C); n,=struct.unpack_from('<H',f,0x2C)
    segs=[struct.unpack_from('<IIIII',f,ph+i*32) for i in range(n)]
    segs=[s for s in segs if s[0]==1 and s[4]]
    if segs[0][2]==0x100000: return 0x100000,segs[0][1],segs[0][4],0x38DA80
    return segs[0][2],segs[0][1],sum(s[4] for s in segs),segs[0][2]+segs[0][4]
base,off,size,code_hi=_layout(f)
def w(a): return struct.unpack_from('<I',f,off+a-base)[0]
def ends_block(a):  # instruction at a is jr ra or j
    x=w(a); return x==0x03e00008 or (x>>26)==2
rows=list(csv.DictReader(open(path))); hdr=list(rows[0].keys())
fs={int(r['Start'],16):r for r in rows}
starts=sorted(fs)
def entry_ok(p,prev_end):
    if p==prev_end: return True
    q=p-4
    while q>=base and w(q)==0 and p-q<=16: q-=4
    if q-4>=base and ends_block(q-4): return True   # q is the delay slot
    return (w(p)>>16)==0x27bd and (w(p)&0x8000)!=0
cands={}
for a in range(base,base+size,4):
    p=w(a)
    if not (base<=p<code_hi) or p&3 or p in fs: continue
    i=bisect.bisect_right(starts,p)-1
    if i<0: continue
    s=starts[i]; e=int(fs[s]['End'],16)
    if p>=e:
        if entry_ok(p,e): cands.setdefault(p,('gap',[]))[1].append(a)
    elif entry_ok(p,-1):
        cands.setdefault(p,('mid',[]))[1].append(a)
print('candidates',len(cands),'gap',sum(v[0]=='gap' for v in cands.values()),file=sys.stderr)
if '-v' in sys.argv:
    for p in sorted(cands): print(hex(p),cands[p][0],[hex(x) for x in cands[p][1][:3]])
if apply:
    allst=sorted(set(starts)|set(cands))
    for p in sorted(cands):
        kind=cands[p][0]
        j=bisect.bisect_right(allst,p); nxt=allst[j] if j<len(allst) else code_hi
        if kind=='gap':
            q=p
            while q<nxt and not ends_block(q): q+=4
            end=min(q+8,nxt) if q<nxt else nxt
            fs[p]={'Name':f'FUN_{p:08x}','Start':f'0x{p:08X}','End':f'0x{end:08X}','Size':str(end-p)}
        else:
            st=sorted(fs); i=bisect.bisect_right(st,p)-1; r=fs[st[i]]; s=st[i]; e=int(r['End'],16)
            if not (s<p<e): continue
            r['End']=f'0x{p:08X}'; r['Size']=str(p-s)
            fs[p]={'Name':f'FUN_{p:08x}','Start':f'0x{p:08X}','End':f'0x{e:08X}','Size':str(e-p)}
    # never overlap
    st=sorted(fs)
    for a,b in zip(st,st[1:]):
        if int(fs[a]['End'],16)>b: fs[a]['End']=f'0x{b:08X}'; fs[a]['Size']=str(b-a)
    with open(path,'w',newline='') as o:
        wr=csv.DictWriter(o,fieldnames=hdr,lineterminator='\n'); wr.writeheader(); wr.writerows(fs[k] for k in sorted(fs))
