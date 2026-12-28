#!/usr/bin/env python3
"""Hide ___cxa_throw from the indirect symbol tables of the Metal plugin and Turnip, sign both again and update trust.json.

KSCrash 2.6.0 (Coolapk and others) takes over dyld's debugger notification, which comes before the fixups of a library that is being loaded. It looks
___cxa_throw up in the library's pointer sections, replaces the pointer and leaves the page read-only: dyld's fixups then fault. The system's libraries
are in the shared cache and have no such moment; these two are files. dyld binds through the fixup chains and does not read the table."""
import json, os, re, struct, subprocess, sys
from pathlib import Path

D = Path(os.environ.get('ADRENO_PLUGIN_DIR') or Path(__file__).resolve().parents[1]/'refs/t733-core/build/adreno-metal-plugin'); B = D/'NativeAdrenoMetal.bundle'

def hide(path):
    d = bytearray(path.read_bytes()); at = 32; sections = []
    for _ in range(struct.unpack_from('<I', d, 16)[0]):
        cmd, size = struct.unpack_from('<II', d, at)
        if cmd == 0x19:
            for s in range(struct.unpack_from('<I', d, at + 64)[0]):
                o = at + 72 + 80*s; length = struct.unpack_from('<Q', d, o + 40)[0]; flags, first = struct.unpack_from('<II', d, o + 64)
                if flags & 0xff in (6, 7): sections.append((first, length//8))
        elif cmd == 2: symbols, _, strings, _ = struct.unpack_from('<4I', d, at + 8)
        elif cmd == 0xb: table = struct.unpack_from('<I', d, at + 56)[0]
        at += size
    n = 0
    for first, count in sections:
        for i in range(first, first + count):
            s = struct.unpack_from('<I', d, table + 4*i)[0]
            if s & 0xc0000000: continue
            name = strings + struct.unpack_from('<I', d, symbols + 16*s)[0]
            if d[name:name + 13] == b'___cxa_throw\0': struct.pack_into('<I', d, table + 4*i, 0x80000000); n += 1
    if n: path.write_bytes(d)
    return n

def sign(path, name):
    subprocess.run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--identifier', name, path], check=True)
    subprocess.run(['codesign', '--verify', '--strict', path], check=True)
    t = subprocess.run(['codesign', '-d', '--verbose=4', path], capture_output=True, text=True, check=True).stderr
    assert re.search(r'^Page size=4096$', t, re.M); return re.search(r'^CDHash=([a-f0-9]{40})$', t, re.M)[1]

n = [hide(B/'libvulkan_freedreno.dylib'), hide(B/'NativeAdrenoMetal')]; print('hidden:', n)
if any(n):
    t = json.loads((D/'trust.json').read_text()); t['turnip_cdhash'] = sign(B/'libvulkan_freedreno.dylib', 'org.blu-sharky.turnip')
    t['cdhash'] = sign(B, 'org.blu-sharky.NativeAdrenoMetal'); t['executable_bytes'] = (B/'NativeAdrenoMetal').stat().st_size
    (D/'trust.json').write_text(json.dumps(t, indent=2) + '\n'); print(t['cdhash'], t['turnip_cdhash'])
