"""file-disk.py GIB DISK TABLE: a disk for the emulator with the system in scattered runs of its darwin partition, and the table of them (a test of FilePartition.h)"""
import random,struct,subprocess,sys; from pathlib import Path
T=Path(__file__).resolve().parent; R=T.parents[1]; sys.argv,a=['x','/dev/null',sys.argv[2]],sys.argv[1:]
exec(open(R/'qemu-zijin/make-disk.py').read())
total=int(subprocess.run([sys.executable,T/'file-size.py',a[0]],capture_output=True,text=True).stdout)*256; random.seed(5); runs=[]; left=total
while left: n=min(left,random.choice((1,3,17,999,40000,700001))); runs.append(n); left-=n
part=PARTS[34][2]-PARTS[34][1]+1; gap=(part-total-3000000)//len(runs); at=2900000; place=[]
for n in runs: place.append([at,n]); at+=n+random.randrange(gap)
order=place[:]; random.shuffle(order); assert at<part
Path(a[2]).write_bytes(b''.join(struct.pack('<2I',*p) for p in order)); base=PARTS[34][1]; img=open(R/'ios17/system/darwin.img','rb'); done=0; size=img.seek(0,2)
with open(a[1],'r+b') as f:
    for p,n in order:
        img.seek(done); f.seek((base+p)*4096); z=min(n*4096,max(0,size-done)); done+=n*4096
        while z: d=img.read(min(z,4<<20)); f.write(d); z-=len(d)
print(len(order),'runs',total*4096,'bytes')
