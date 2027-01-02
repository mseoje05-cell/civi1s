#!/usr/bin/env python3
"""seed-size.py GIB IN.dbr OUT.dbr: the data volume's seed with a container of that size (smaller, too), as UniXNU/scripts/seed-data-grow.py does for a larger one."""
import plistlib, subprocess, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'UniXNU/drivers/DarwinBoot/Test')); import packed_ramdisk as p
gib, src, out = int(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]); logical, extents = p.regions(src.read_bytes()); run = lambda *a: subprocess.run(a, check=True, capture_output=True, text=True).stdout
with tempfile.TemporaryDirectory(prefix='seed-', dir=out.resolve().parent) as td:
    raw = Path(td)/'seed.raw'
    with raw.open('wb') as f:
        f.truncate(logical)
        for o, d in extents: f.seek(o); f.write(d)
    a = plistlib.loads(run('hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nomount', '-plist', str(raw)).encode())
    disks = [e['dev-entry'].replace('/dev/', '') for e in a['system-entities']]; whole = next(d for d in disks if d[4:].isdigit())
    try:
        L = plistlib.loads(run('diskutil', 'apfs', 'list', '-plist').encode())['Containers']; c = next(c['ContainerReference'] for c in L if any(s['DeviceIdentifier'] in disks for s in c['PhysicalStores']))
        print(run('diskutil', 'apfs', 'resizeContainer', c, f'{gib*2**30}B').strip().splitlines()[-1])
        size = next(c2['CapacityCeiling'] for c2 in plistlib.loads(run('diskutil', 'apfs', 'list', '-plist').encode())['Containers'] if c2['ContainerReference'] == c)
    finally: subprocess.run(['hdiutil', 'detach', whole], capture_output=True)
    assert size == gib*2**30, size
    with raw.open('r+b') as f: f.truncate(size)
    print(p.pack(raw, out))
