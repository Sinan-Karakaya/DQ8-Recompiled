"""Extend a function whose recorded end falls through (no jr ra / j + delay slot) up to the next jr ra.
Usage: fallthrough.py <elf> <functions.csv> [--apply]"""
import csv,struct,sys
elf,path=sys.argv[1],sys.argv[2]; apply='--apply' in sys.argv
f=open(elf,'rb').read()
ph,=struct.unpack_from('<I',f,0x1C); n,=struct.unpack_from('<H',f,0x2C)
segs=[]
for i in range(n):
    t,o,va,_,fs,ms=struct.unpack_from('<6I',f,ph+i*32)
    if t==1 and fs: segs.append((va,o,fs))
def w(a):
    for va,o,fs in segs:
        if va<=a<va+fs: return struct.unpack_from('<I',f,o+a-va)[0]
    return None
rows=list(csv.DictReader(open(path))); hdr=list(rows[0].keys())
starts=sorted(int(r['Start'],16) for r in rows)
import bisect
def ends_flow(x):
    if x is None: return True
    op=x>>26; fn=x&63
    return (op==0 and fn in (8,9)) or op in (2,) or x==0x03e00008
fixed=0
for r in rows:
    s=int(r['Start'],16); e=int(r['End'],16)
    if e-s<8: continue
    last=w(e-8)  # instruction before delay slot
    if last is None: continue
    op=last>>26; fn=last&63
    if (op==0 and fn==8) or op==2: continue   # jr / j
    if op==4 and ((last>>21)&31)==0 and ((last>>16)&31)==0: continue  # b (beq zero,zero)
    if op==1 and ((last>>16)&31)==1 and ((last>>21)&31)==0: continue  # bal/bgez zero
    i=bisect.bisect_right(starts,s); nxt=starts[i] if i<len(starts) else None
    if nxt is None or nxt<=e: continue
    # look for jr ra inside the gap
    a=e; newend=None
    while a<nxt:
        if w(a)==0x03e00008: newend=a+8; break
        a+=4
    if newend and newend<=nxt:
        fixed+=1; print(r['Name'],hex(s),hex(e),'->',hex(newend))
        if apply: r['End']=f'0x{newend:08X}'; r['Size']=str(newend-s)
print('candidates',fixed,file=sys.stderr)
if apply:
    with open(path,'w',newline='') as o:
        wr=csv.DictWriter(o,fieldnames=hdr,lineterminator='\n'); wr.writeheader(); wr.writerows(rows)
