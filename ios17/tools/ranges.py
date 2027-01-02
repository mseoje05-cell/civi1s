#!/usr/bin/env python3
"""ranges.py CACHE_DIR OUT: the code of a dyld shared cache, as the kernel's table /chosen/arm64e-code wants it (cs_arm64e_init): for every file
the pairs of first and end word (offsets in the file / 4) of its images' code sections and its stub islands"""
import mmap,os,struct,sys
from pathlib import Path
D=Path(sys.argv[1]); F={}
for p in sorted(D.glob('dyld_shared_cache_arm64e*')):
    if p.name.endswith(('.symbols','.atlas','.map')): continue
    F[p.name]=mmap.mmap(os.open(p,os.O_RDONLY),0,access=mmap.ACCESS_READ)
maps=[]; R={n:set() for n in F}
for n,m in F.items():
    o,c=struct.unpack_from('<2I',m,16); mo,mc=struct.unpack_from('<2I',m,0x138)
    for i in range(c): maps.append((*struct.unpack_from('<3Q',m,o+32*i),n))
    for i in range(mc):                     # with slide info: address size fileoff slideoff slidesize flags maxprot initprot
        a,s,f,_,_,fl,_,ip=struct.unpack_from('<6Q2I',m,mo+56*i)
        if fl&8: R[n].add((f,f+s))          # TEXT_STUBS
maps.sort()
def at(a):
    for v,s,f,n in maps:
        if v<=a<v+s: return n,a-v+f
main=F['dyld_shared_cache_arm64e']; heads=set()
o,c=struct.unpack_from('<2Q',main,0x88)     # imagesText
for i in range(c): heads.add(struct.unpack_from('<Q',main,o+32*i+16)[0])
o,c=struct.unpack_from('<2I',main,0x1c0)    # images
for i in range(c): heads.add(struct.unpack_from('<Q',main,o+32*i)[0])
dy,=struct.unpack_from('<Q',main,0x78)      # dyldInCacheMH (of older headers) is checked by its magic
skipped=0; odd={}
for h in sorted(heads|{dy}):
    w=at(h)
    if not w or F[w[0]][w[1]:w[1]+4]!=b'\xcf\xfa\xed\xfe': skipped+=1; continue
    m=F[w[0]]; nc,=struct.unpack_from('<I',m,w[1]+16); q=w[1]+32
    for _ in range(nc):
        cmd,sz=struct.unpack_from('<2I',m,q)
        if cmd==0x19:
            ip,ns=struct.unpack_from('<2I',m,q+60)
            for j in range(ns):
                s=q+72+80*j; name=m[s:s+16].rstrip(b'\0'); a,size=struct.unpack_from('<2Q',m,s+32); fl,=struct.unpack_from('<I',m,s+64)
                if fl&0x80000400 or (ip&4 and fl==0 and name.startswith((b'__text',b'text'))):
                    if size: n,f=at(a); R[n].add((f&~3,f+size+3&~3))
        q+=sz
out=[]; total=pairs=0
for n,r in R.items():
    g=[]
    for a,b in sorted(r):
        if g and a-g[-1][1]<64: g[-1][1]=max(b,g[-1][1])
        else: g.append([a,b])
    if g: out.append((n,g)); pairs+=len(g); total+=sum(b-a for a,b in g)
blob=struct.pack('<I',len(out))+b''.join(struct.pack('<48sI',n.encode(),len(g)) for n,g in out)+b''.join(struct.pack('<2I',a//4,b//4) for _,g in out for a,b in g)
Path(sys.argv[2]).write_bytes(blob); print(len(heads),'images',skipped,'without a header;',len(out),'files',pairs,'pairs',total>>20,'MB of code; table',len(blob),'bytes')
