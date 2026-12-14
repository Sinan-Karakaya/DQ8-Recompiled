"""Linear-sweep carve of uncovered code gaps (below the code end) into functions.
A piece starts at the first non-nop word and ends after jr ra / j + delay slot.
Usage: gapfill.py <elf> <functions.csv> [--apply]"""
import csv,struct,sys
elf,path=sys.argv[1],sys.argv[2]; apply='--apply' in sys.argv
f=open(elf,'rb').read(); base=0x100000; off=0x180; code_hi=0x38DA80
w=lambda a: struct.unpack_from('<I',f,off+a-base)[0]
term=lambda x: x==0x03e00008 or (x>>26)==2
rows=list(csv.DictReader(open(path))); hdr=list(rows[0].keys())
fs={int(r['Start'],16):r for r in rows}; st=sorted(fs)
new=[]; ext=[]
for s,s2 in zip(st,st[1:]):
    e=int(fs[s]['End'],16)
    if s2<=e or e>=code_hi: continue
    if not any(term(w(a)) for a in range(e,s2,4)): continue
    a=e
    prev_open = not (term(w(e-8)) or w(e-4)==0 and term(w(e-12)))
    while a<s2:
        while a<s2 and w(a)==0: a+=4
        if a>=s2: break
        b=a
        while b<s2 and not term(w(b)): b+=4
        end=min(b+8,s2)
        if a==e and prev_open: ext.append((s,end))
        else: new.append((a,end))
        a=end
print('pieces',len(new),'extensions',len(ext),file=sys.stderr)
if '-v' in sys.argv:
    for a,b in new: print(hex(a),hex(b))
if apply:
    for a,b in ext: fs[a]['End']=f'0x{b:08X}'; fs[a]['Size']=str(b-a)
    for a,b in new: fs[a]={'Name':f'FUN_{a:08x}','Start':f'0x{a:08X}','End':f'0x{b:08X}','Size':str(b-a)}
    with open(path,'w',newline='') as o:
        wr=csv.DictWriter(o,fieldnames=hdr,lineterminator='\n'); wr.writeheader(); wr.writerows(fs[k] for k in sorted(fs))
