"""place.py LOG TABLE [DATA_GIB]: the last `room` listing in a phone log, as the runs of the iPadOS darwin partition (TABLE: u32 pairs, first block and count; FilePartition.h).

A block of the Data container lies in the partition behind the store's header and bitmap, and the store ends 1 GiB before the partition does."""
import re,struct,sys; from pathlib import Path
PART=61857786-40886272+1; RESERVE=262144; pages=int(sys.argv[3] if len(sys.argv)>3 else 64)*2**18; base=PART-RESERVE-pages
text=Path(sys.argv[1]).read_text(errors='replace'); at=[m.start() for m in re.finditer(r'room: run 0 ',text)]; assert at,'no listing in the log'; text=text[at[-1]:]
end=re.search(r'room: end, (\d+) runs, (\d+) bytes',text); assert end,'the listing has no end'
runs=[tuple(map(int,m)) for m in re.findall(r'room: run (\d+) (\d+) (\d+) (\d+)',text[:end.start()])]; n,size=map(int,end.groups())
assert [r[0] for r in runs]==list(range(n)),f'{len(runs)} of {n} runs in the log'; f=0; out=[]
for i,file,disk,blocks in runs:
    assert file==f and disk and disk+blocks<=pages,(i,file,disk,blocks); f+=blocks; out.append((base+disk,blocks))
assert f*4096==size; s=sorted(out); assert all(a+b<=c for (a,b),(c,_) in zip(s,s[1:]))
Path(sys.argv[2]).write_bytes(b''.join(struct.pack('<2I',*r) for r in out)); print(n,'runs',size,'bytes, partition blocks',s[0][0],'to',sum(s[-1])-1)
