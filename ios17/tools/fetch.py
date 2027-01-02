"""fetch.py URL FILE SIZE: the rest of FILE (what is there is kept) in 32 MiB pieces, eight at a time; a stalled piece is asked for again"""
import os,subprocess,sys
from concurrent.futures import ThreadPoolExecutor
url,path,size=sys.argv[1],sys.argv[2],int(sys.argv[3]); P=32<<20
start=os.path.getsize(path)//P*P; fd=os.open(path,os.O_RDWR); done=[start]
def piece(at):
    n=min(P,size-at)
    for _ in range(30):
        r=subprocess.run(['curl','-sS','-L','--fail','--connect-timeout','15','--speed-limit','200000','--speed-time','10','-r',f'{at}-{at+n-1}',url],capture_output=True)
        if r.returncode==0 and len(r.stdout)==n: break
    else: raise SystemExit(f'piece {at} failed: {r.stderr[-200:]}')
    os.pwrite(fd,r.stdout,at); done[0]+=n
    if done[0]//P%16==0: print(f'{done[0]/1e9:.1f} GB',flush=True)
with ThreadPoolExecutor(8) as e: list(e.map(piece,range(start,size,P)))
print('complete',os.path.getsize(path)==size)
