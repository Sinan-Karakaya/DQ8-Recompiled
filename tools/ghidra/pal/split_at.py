"""Split functions at every code pointer stored in a table [lo,hi) (e.g. a ctor table).
Usage: split_at.py <elf> <functions.csv> <lo-hex> <hi-hex> [--apply]"""
import csv,struct,sys,bisect
elf,path,lo,hi=sys.argv[1],sys.argv[2],int(sys.argv[3],16),int(sys.argv[4],16)
f=open(elf,'rb').read()
ptrs=sorted(set(struct.unpack_from('<I',f,0x180+a-0x100000)[0] for a in range(lo,hi,4)))
rows=list(csv.DictReader(open(path))); hdr=list(rows[0].keys())
fs={int(r['Start'],16):r for r in rows}
n=0
for p in ptrs:
    if p in fs: continue
    starts=sorted(fs); i=bisect.bisect_right(starts,p)-1
    if i<0: continue
    s=starts[i]; r=fs[s]; e=int(r['End'],16)
    if not (s<p<e): print('uncovered',hex(p)); continue
    r['End']=f'0x{p:08X}'; r['Size']=str(p-s)
    fs[p]={'Name':f'ctor_{p:08x}','Start':f'0x{p:08X}','End':f'0x{e:08X}','Size':str(e-p)}
    n+=1
print('split',n,file=sys.stderr)
with open(path,'w',newline='') as o:
    w=csv.DictWriter(o,fieldnames=hdr,lineterminator='\n'); w.writeheader(); w.writerows(fs[k] for k in sorted(fs))
