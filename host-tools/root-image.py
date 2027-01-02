#!/usr/bin/env python3
"""Sign the two root windows of userdata-root.img and append their hash tables as "<window>.vroot" objects (manifest version 2).

  root-image.py IMAGE POLICIES KEYDIR [OS_UUID SYSTEMOS_UUID]

The windows stay byte for byte as Apple ships them. POLICIES gets the 544-byte signed headers the kernel links.
The result is the image for the phone's `darwin` partition (never `userdata`, which is Android's).
"""
import concurrent.futures, hashlib, json, struct, subprocess, sys
from pathlib import Path
R = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(R/'UniXNU/kits/VerifiedRoot/tools')); import manifest
UUID = {'OS': '04769D26-2CA0-4825-B443-E2E5F88300F2', 'SystemOS': '8846FE78-2910-4297-AF97-D59BB6F8FC16'}
MIB = 1 << 20

class Window:
    def __init__(self, path, offset, size): self.f = open(path, 'rb', buffering=8*MIB); self.f.seek(offset); self.left = size
    def read(self, n): d = self.f.read(min(n, self.left)); self.left -= len(d); return d

def sign(job):
    image, policies, keys, name, offset, size, uuid = job
    r = manifest.make(Window(image, offset, size), size, keys/'owner.pem', keys/'owner-public.pem', uuid, 1, policies/name)
    (policies/name/'manifest.header.bin').write_bytes((policies/name/'manifest.bin').read_bytes()[:544]); (policies/name/'manifest.bin').unlink()
    return name, r

if __name__ == '__main__':
    if sys.argv[4:]: UUID['OS'], UUID['SystemOS'] = sys.argv[4:]
    image, policies, keys = map(Path, sys.argv[1:4]); policies.mkdir(parents=True, exist_ok=True)
    if not (keys/'owner.pem').exists():
        keys.mkdir(parents=True, exist_ok=True, mode=0o700)
        subprocess.run(['openssl', 'genrsa', '-out', keys/'owner.pem', '3072'], check=True, capture_output=True); (keys/'owner.pem').chmod(0o600)
        subprocess.run(['openssl', 'rsa', '-in', keys/'owner.pem', '-pubout', '-out', keys/'owner-public.pem'], check=True, capture_output=True)
    head = image.open('rb').read(4096); assert head[:8] == b'SHNGROOT' and hashlib.sha256(head[:4064]).digest() == head[4064:]
    entry = [struct.unpack_from('<32sQQII32s40s', head, 24+128*i) for i in range(struct.unpack_from('<I', head, 12)[0])]
    entry = [e for e in entry if e[4] == 1]; names = [e[0].rstrip(b'\0').decode() for e in entry]; assert names == ['OS', 'SystemOS']
    with concurrent.futures.ProcessPoolExecutor(2) as pool:
        for (name, r), e in zip(pool.map(sign, [(image, policies, keys, n, e[1], e[2], UUID[n]) for n, e in zip(names, entry)]), entry):
            assert r['image_sha256'] == e[5].hex(), name+': the window differs from the manifest'
            print(name, r['image_bytes'], 'bytes', r['block_count'], 'blocks signed')
    cursor = max((e[1]+e[2]+MIB-1)//MIB*MIB for e in entry)
    with image.open('r+b') as f:
        f.truncate(cursor)
        for n in names:
            t = (policies/n/'hashes.bin').read_bytes(); f.seek(cursor); f.write(t)
            entry.append((f'{n}.vroot'.encode(), cursor, len(t), 4096, 3, hashlib.sha256(t).digest(), bytes(40))); cursor += (len(t)+MIB-1)//MIB*MIB
        f.truncate(cursor); h = bytearray(4096); h[:8] = b'SHNGROOT'; struct.pack_into('<IIQ', h, 8, 2, len(entry), cursor)
        for i, e in enumerate(entry): struct.pack_into('<32sQQII32s40s', h, 24+128*i, *e)
        h[4064:] = hashlib.sha256(h[:4064]).digest(); f.seek(0); f.write(h)
    assert cursor <= (61857786-40886272+1)*4096
    print('image', cursor, 'bytes')
