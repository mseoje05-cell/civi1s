#!/usr/bin/env python3
"""Hide ___cxa_throw from the indirect symbol tables of the Metal plugin and Turnip, sign both again and update trust.json.

KSCrash 2.6.0 (Coolapk and others) takes over dyld's debugger notification, which comes before the fixups of a library that is being loaded. It looks
___cxa_throw up in the library's pointer sections, replaces the pointer and leaves the page read-only: dyld's fixups then fault. The system's libraries
are in the shared cache and have no such moment; these two are files. dyld binds through the fixup chains and does not read the table.

Mesa refers to thousands of entry points that nothing defines (weak, null when missing). In Turnip's binds each was looked for in every library of the
process, under dyld's lock: 0.7 to 1 s of an app's start, its main thread waiting. Those binds are left out: the pointers are null in the file."""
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

def uleb(d, at):
    value = shift = 0
    while True:
        b = d[at]; at += 1; value |= (b & 127) << shift; shift += 7
        if b < 128: return value, at

def to_uleb(v):
    out = bytearray()
    while v > 127: out.append(v & 127 | 128); v >>= 7
    return bytes(out + bytes([v]))

def settle(path):
    """Leave the binds of weak symbols that any library might define (none does) out of the table."""
    d = bytearray(path.read_bytes()); at = 32; segments = []; info = None
    for _ in range(struct.unpack_from('<I', d, 16)[0]):
        cmd, size = struct.unpack_from('<II', d, at)
        if cmd == 0x19: segments.append(struct.unpack_from('<Q', d, at + 40)[0])
        elif cmd == 0x80000022: info = struct.unpack_from('<II', d, at + 16)
        at += size
    if not info: return 0
    start, size = info; at = start; library = kind = segment = offset = 0; symbol = b''; flags = 0; out = bytearray(); last = (None, None); gone = 0
    def bind():
        nonlocal last, gone
        if library == -2 and flags & 1:
            assert symbol.lstrip(b'_').startswith((b'tu_', b'vk_', b'wsi_', b'Z')) and kind == 1, symbol
            assert not any(d[segments[segment] + offset:segments[segment] + offset + 8]), 'not null in the file'
            gone += 1; return
        assert library > 0, (library, symbol)
        if library != last[0]: out.extend(bytes([0x10 | library]) if library < 16 else b'\x20' + to_uleb(library))
        if symbol != last[1]: out.extend(bytes([0x40 | flags]) + symbol + b'\0')
        if last == (None, None): out.append(0x50 | kind)
        assert kind == 1
        last = (library, symbol); out.extend(bytes([0x70 | segment]) + to_uleb(offset) + b'\x90')
    while at < start + size:
        op, low = d[at] & 0xf0, d[at] & 15; at += 1
        if op == 0: break
        elif op == 0x10: library = low
        elif op == 0x20: library, at = uleb(d, at)
        elif op == 0x30: library = low - 16 if low else 0
        elif op == 0x40: end = d.index(0, at); symbol = bytes(d[at:end]); flags = low; at = end + 1
        elif op == 0x50: kind = low
        elif op == 0x70: segment = low; offset, at = uleb(d, at)
        elif op == 0x80: more, at = uleb(d, at); offset = offset + more & (1 << 64) - 1
        elif op == 0x90: bind(); offset += 8
        elif op == 0xa0: bind(); more, at = uleb(d, at); offset = offset + 8 + more & (1 << 64) - 1
        elif op == 0xb0: bind(); offset += 8 + 8*low
        elif op == 0xc0:
            times, at = uleb(d, at); skip, at = uleb(d, at)
            for _ in range(times): bind(); offset += 8 + skip
        else: raise ValueError(hex(op))
    if gone:
        assert len(out) < size; d[start:start + size] = out + bytes(size - len(out)); path.write_bytes(d)
    return gone

def sign(path, name):
    subprocess.run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--identifier', name, path], check=True)
    subprocess.run(['codesign', '--verify', '--strict', path], check=True)
    t = subprocess.run(['codesign', '-d', '--verbose=4', path], capture_output=True, text=True, check=True).stderr
    assert re.search(r'^Page size=4096$', t, re.M); return re.search(r'^CDHash=([a-f0-9]{40})$', t, re.M)[1]

n = [hide(B/'libvulkan_freedreno.dylib'), hide(B/'NativeAdrenoMetal')]; left = settle(B/'libvulkan_freedreno.dylib'); print('hidden:', n, 'binds left out:', left)
if any(n) or left:
    t = json.loads((D/'trust.json').read_text()); t['turnip_cdhash'] = sign(B/'libvulkan_freedreno.dylib', 'org.blu-sharky.turnip')
    t['cdhash'] = sign(B, 'org.blu-sharky.NativeAdrenoMetal'); t['executable_bytes'] = (B/'NativeAdrenoMetal').stat().st_size
    (D/'trust.json').write_text(json.dumps(t, indent=2) + '\n'); print(t['cdhash'], t['turnip_cdhash'])
