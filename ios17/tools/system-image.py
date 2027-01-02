#!/usr/bin/env python3
"""system-image.py OUT NAME=DMG...: the disks of these images, byte for byte, behind an SHNGROOT manifest (version 1); host-tools/root-image.py signs it."""
import hashlib, struct, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'UniXNU/scripts')); from unixnu import userdata as u
out = Path(sys.argv[1]); rows, at = [], u.MIB
with out.open('wb') as f:
    for name, dmg in (a.split('=', 1) for a in sys.argv[2:]):
        size, h, done = u.image_size(dmg), hashlib.sha256(), 0; f.seek(at)
        for d in u.disk_blocks(Path(dmg), size): f.write(d); h.update(d); done += len(d)
        assert done == size; rows.append((name.encode(), at, size, 512, 1, h.digest(), bytes(40))); print(name, size, h.hexdigest(), flush=True)
        at += (size + u.MIB - 1)//u.MIB*u.MIB
    f.truncate(at); b = bytearray(4096); b[:8] = b'SHNGROOT'; struct.pack_into('<IIQ', b, 8, 1, len(rows), at)
    for i, r in enumerate(rows): struct.pack_into('<32sQQII32s40s', b, 24+128*i, *r)
    b[4064:] = hashlib.sha256(b[:4064]).digest(); f.seek(0); f.write(b)
print('image', at, 'bytes')
