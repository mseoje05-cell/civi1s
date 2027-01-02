#!/usr/bin/env python3
"""fips.py CACHE_DIR: text fixups that store the HMAC of corecrypto's code as cs_arm64e_page rewrites it in place of Apple's (cc_fips_test compares them)."""
import hashlib, hmac, os, struct, sys
from pathlib import Path
R = Path(__file__).resolve().parents[2]; os.environ['DSC'] = sys.argv[1]; sys.path[:0] = [str(R/'host-tools'), str(R/'scratch')]; import dsc, dscx
def plain(x):
    rn, base = x >> 5 & 31, x & 0x3ff
    if x & 0xfffffbff == 0xd65f0bff: return 0xd65f03c0
    if x & 0xfffff800 == 0xd71f0800 or x & 0xfffff81f == 0xd61f081f: return 0xd61f0000 | rn << 5
    if x & 0xfffff800 == 0xd73f0800 or x & 0xfffff81f == 0xd63f081f: return 0xd63f0000 | rn << 5
    if (x & 0xffffc000 == 0xdac10000 and (not x & 0x2000 or rn == 31)) or x & 0xfffffbe0 == 0xdac143e0: return 0xd503201f
    if x & 0xffe0fc00 == 0x9ac03000: return 0xca000000 | x & 0x001f03ff
    if x & 0xff200400 == 0xf8200400:
        o = x >> 12 & 0x1ff | x >> 13 & 0x200; o = (o - 0x400 if o & 0x200 else o) * 8
        if x & 0x800: return 0xf8400c00 | (o & 0x1ff) << 12 | base if -256 <= o <= 255 else x
        return 0xf9400000 | o // 8 << 10 | base if o >= 0 else 0xf8400000 | (o & 0x1ff) << 12 | base if o >= -256 else x
    if x & 0x3f200c00 == 0x19000000 and not x & 0x001ff000 and not x & 0x00800000: return x & 0xc0000000 | (0x38bfc000 if x & 0x00400000 else 0x089ffc00) | base
    return x
a, n = next((s[2], s[3]) for s in dscx.seg('/libcorecrypto.dylib') if s[:2] == ('__TEXT', '__text')); t = dscx.rd(a, n)
b = next(i[0] for i in dsc.images if i[2].endswith('/libcorecrypto.dylib'))
at = next(v for v, m, s in dsc.syms(b) if m[s:s+23] == b'_fipspost_precalc_hmac\0'); old = dscx.rd(at, 32)
assert hmac.new(b'\0', t, hashlib.sha256).digest() == old, 'the stored value is not that of the code as shipped'
new = hmac.new(b'\0', struct.pack('<%dI' % (n//4), *map(plain, struct.unpack('<%dI' % (n//4), t))), hashlib.sha256).digest()
f, o = dscx.where(at)
for i in (0, 16): print('%s,%x,%s,%s' % (f, o+i, old[i:i+16].hex(), new[i:i+16].hex()))
