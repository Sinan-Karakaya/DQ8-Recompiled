"""Resolve the full register address of every [mmio] site in a dq8.toml.

The analyzer records only the lui base (e.g. 0x10000000) for an access built
as lui+ori / lui+addiu, and ps2_recomp then emits a load/store of that base:
`lui v0,0x1000; ori v0,0x1010; lw v0,0(v0)` reads T0_COUNT instead of T2_MODE.
This walks back from each site to the instruction that set the base register,
replays lui/ori/addiu/daddiu on it, and adds the access offset.
Usage: fix_mmio_addresses.py <elf> <dq8.toml> [--only-timers] [--apply]"""
import re,struct,sys
elf,toml=sys.argv[1],sys.argv[2]; apply='--apply' in sys.argv
# --only-timers: rewrite only EE timer registers (0x10000000-0x10001FFF)
only_timers='--only-timers' in sys.argv
f=open(elf,'rb').read()
ph,=struct.unpack_from('<I',f,0x1C); n,=struct.unpack_from('<H',f,0x2C)
segs=[struct.unpack_from('<IIIII',f,ph+i*32) for i in range(n)]
seg=[s for s in segs if s[0]==1 and s[4]][0]; base,off=seg[2],seg[1]
w=lambda a: struct.unpack_from('<I',f,off+a-base)[0]
sx=lambda v:(v^0x8000)-0x8000
def resolve(site):
    x=w(site); rs=(x>>21)&31; imm=sx(x&0xffff)
    # walk back to the lui that defines rs
    a=site-4; chain=[]
    while a>=site-0x80:
        y=w(a); op=y>>26; rt=(y>>16)&31; ys=(y>>21)&31
        if op==0x0f and rt==rs: break                     # lui rs
        if op in (0x0d,0x09,0x19) and rt==rs and ys==rs: chain.append(y)   # ori/addiu/daddiu rs,rs
        elif op in (0x0d,0x09,0x19) and rt==rs: return None   # defined from another reg
        elif op==0 and (y&0x3f) in (0x25,0x2d,0x21) and ((y>>11)&31)==rs: return None
        elif op in (0x20,0x21,0x23,0x24,0x25,0x27,0x37,0x1e) and rt==rs: return None
        elif op==3 or (y&0xfc00003f)==0x00000009: return None   # call clobbers
        a-=4
    else:
        return None
    v=(w(a)&0xffff)<<16
    for y in reversed(chain):
        op=y>>26
        v = v|(y&0xffff) if op==0x0d else (v+sx(y&0xffff))&0xffffffff
    return (v+imm)&0xffffffff
t=open(toml).read(); i=t.index('[mmio]'); head,body=t[:i],t[i:]
changed=0; unresolved=0
def sub(m):
    global changed,unresolved
    site=int(m.group(1),16); old=int(m.group(2),16)
    r=resolve(site)
    if r is None: unresolved+=1; return m.group(0)
    phys=r&0x1fffffff if r>=0xa0000000 else r
    if only_timers and not (0x10000000<=phys<0x10002000): return m.group(0)
    if phys!=old:
        changed+=1
        if '-v' in sys.argv: print(f'{site:#x}: {old:#x} -> {phys:#x}')
        return f'"0x{m.group(1)}" = "0x{phys:08x}"'
    return m.group(0)
body=re.sub(r'"(0x[0-9A-Fa-f]+)"\s*=\s*"0x([0-9A-Fa-f]+)"',lambda m: sub(type('M',(),{'group':lambda s,k: m.group(0) if k==0 else (m.group(1)[2:] if k==1 else m.group(2))})()),body)
print('changed',changed,'unresolved',unresolved,file=sys.stderr)
if apply: open(toml,'w').write(head+body)
