"""A function that starts inside another (an alternate entry kept by
merge_split_functions.py) must end where its container ends; an earlier end
cuts the shared epilogue and strands the guest mid-function.
Usage: align_nested_ends.py <functions.csv> [--apply]"""
import csv,sys
path=sys.argv[1]; apply='--apply' in sys.argv
rows=list(csv.DictReader(open(path))); hdr=list(rows[0].keys())
fs=sorted(((int(r['Start'],16),int(r['End'],16),r) for r in rows),key=lambda t:t[0])
n=0; cont=[]  # stack of (start,end) containers
for s,e,r in fs:
    while cont and cont[-1][1]<=s: cont.pop()
    if cont and s<cont[-1][1] and e<cont[-1][1]:
        ce=cont[-1][1]; r['End']=f'0x{ce:08X}'; r['Size']=str(ce-s); n+=1; e=ce
    if not cont or e>=cont[-1][1]: cont.append((s,e))
print('nested ends aligned',n,file=sys.stderr)
if apply:
    with open(path,'w',newline='') as o:
        wr=csv.DictWriter(o,fieldnames=hdr,lineterminator='\n'); wr.writeheader(); wr.writerows(r for _,_,r in fs)
