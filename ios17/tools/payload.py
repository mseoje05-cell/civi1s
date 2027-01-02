#!/usr/bin/env python3
"""payload.py OUT [--gpu ADDON TRUST] [--file TABLE SEED] [--drop 'ARG...'] [ARG...]: the iPad system's payload volume made over for the iPhone's: identity, volumes, code table, trust, data, text fixups.

The iPad's is the last one `unixnu.sh payload` wrote; the kernel is the last one built."""
import os, re, shutil, struct, subprocess, sys, tempfile
from pathlib import Path
R = Path(os.environ.get('UNIXNU_WORK') or Path(__file__).resolve().parents[2]); I = R/'ios17'; B = R/'UniXNU/out/zijin/ipados-17.7.11-21H461/zijin16k'
sys.path.insert(0, str(R/'qemu-zijin')); import adt
OS, SYSOS = '8CDE6C4B-6EBC-48B4-B30C-1CAA92C8A9B2', 'BEE438B6-1B1C-4625-AD6B-CADD59035809'
a = sys.argv[1:]; out = Path(a.pop(0)); gpu = None; drop = []; mem_window = None; mem_outside = True; mem_outside_extra = True; baseband = False; bbu_log = False
table = None; seed = I/'system/data.dbr'
while a and a[0].startswith('--'):
    flag = a.pop(0)
    if flag == '--gpu': gpu = a[:2]; a = a[2:]
    elif flag == '--file': table, seed = Path(a[0]), Path(a[1]); a = a[2:]   # the system in a file of the iPad's Data volume: its runs, FilePartition.h
    elif flag == '--mem-window': mem_window = int(a.pop(0), 0); mem_outside = False; mem_outside_extra = False
    elif flag == '--mem-outside': mem_outside = True; mem_outside_extra = False
    elif flag == '--mem-outside-extra': mem_outside = True; mem_outside_extra = True
    elif flag == '--no-mem-outside': mem_outside = False; mem_outside_extra = False
    elif flag == '--no-mem-outside-extra': mem_outside_extra = False
    elif flag == '--drop': drop = a.pop(0).split()
    elif flag == '--baseband': baseband = True
    elif flag == '--bbu-log': bbu_log = True
    else: raise SystemExit(f'payload.py: unknown flag {flag}')
if baseband:
    drop.append('disable-commcenter')
# The iPhone 12 mini status bar needs its 375-point canvas. Zijin has no iOS baseband driver unless --baseband is passed.
specified = {arg.split('=')[0] for arg in a} | set(drop)
defaults = ['canvas=1125x2436', 'canvas-aspect=0', 'disable-commcenter=1', 'offline-legacy-unit-scale=3', 'vm_compressor=2',
            'sound=4', 'sound_rate=96000', 'sound_slots=4', 'sound_below=120', 'speaker_board=k9e']
if baseband and 'modem' not in specified:
    a.append('modem=1')
if baseband and 'mic' not in specified:
    a.append('mic=4')
if mem_outside:
    defaults.append('outside-splash-tail=0')
if gpu:
    defaults += ['gpu-addon=1', 'native-adreno-a6xx=2']
for arg in defaults:
    if arg.split('=')[0] not in specified: a.append(arg)
if mem_window is not None and 'window-auto' not in specified: a.append('window-auto=0')
u = lambda *v: struct.pack('<%dI' % len(v), *v); s = lambda *v: b''.join(x.encode() + b'\0' for x in v)
PRODUCT = {'product-name': s('iPhone 12 mini'), 'product-description': s('iPhone 12 mini'), 'product-id': bytes.fromhex('ddeeb91dc0e9cf1f146bff1f0289ec95d9c7e43f'),
  'artwork-device-idiom': s('phone'), 'artwork-display-gamut': s('sRGB'), 'artwork-device-subtype': u(2436), 'artwork-scale-factor': u(3), 'artwork-dynamic-displaymode': s('0'),
  'compatible-device-fallback': s('iPhone12,3'), 'compatible-app-variant': s('0'), 'app-macho-architecture': s('arm64e'), 'thin-bezel': u(1), 'display-corner-radius': u(98, 3),
  'ui-reachability': u(1), 'ui-pip': u(1), 'ui-background-quality': u(100), 'ui-weather-quality': u(100), 'device-perf-memory-class': u(6), 'oled-display': u(1)}
CANVAS_SUBTYPE = {
    (1125, 2436): (2436, 98),
    (1170, 2532): (2532, round(98 * 1170 / 1080)),
    (1179, 2556): (2556, round(98 * 1179 / 1080)),
    (1242, 2688): (2688, round(98 * 1242 / 1080)),
    (1284, 2778): (2778, round(98 * 1284 / 1080)),
    (1290, 2796): (2796, round(98 * 1290 / 1080)),
}
canvas_val = next((x.split('=', 1)[1] for x in reversed(a) if x.startswith('canvas=')), None)
if canvas_val and 'x' in canvas_val:
    cw, ch = (int(p) for p in canvas_val.split('x', 1))
    if (cw, ch) in CANVAS_SUBTYPE:
        subtype, corner_px = CANVAS_SUBTYPE[(cw, ch)]
        PRODUCT['artwork-device-subtype'] = u(subtype)
        PRODUCT['display-corner-radius'] = u(corner_px, 3)
BUTTONS = [('name', s('buttons')), ('compatible', s('buttons')), ('device_type', s('buttons')), ('button-names', s('volup', 'voldown', 'hold')), ('home-button-type', u(2))]
fixups = I/'text-fixups.txt'
def put(t, n, v):
    for p in t[0]:
        if p[0] == n: p[1] = v; return
    t[0].append([n, v, 0])
def kid(t, n): return next(c for c in t[1] if adt.name(c) == n)
with tempfile.TemporaryDirectory() as td:
    td = Path(td); src = B/'payload/payload.img'; shutil.copy(src, td/'p.img'); P = '::/EFI/UniXNU/Payloads/'
    sh = lambda *c, **k: subprocess.run(list(map(str, c)), check=True, **k)
    sh('mcopy', '-i', src, P+'kernel.macho.adt', td/'adt'); sh('mcopy', '-i', src, '::/EFI/UniXNU/unixnu.toml', td/'toml')
    t, _ = adt.parse((td/'adt').read_bytes()); chosen = kid(t, 'chosen')
    put(t, 'model', s('iPhone13,1')); put(t, 'target-type', s('D52g')); put(t, 'target-sub-type', s('D52gAP'))
    put(t, 'compatible', next(v for n, v, _ in t[0] if n == 'compatible').replace(b'J120AP', b'D52gAP'))
    put(chosen, 'root-matching', next(v for n, v, _ in chosen[0] if n == 'root-matching').replace(b'04769D26-2CA0-4825-B443-E2E5F88300F2', OS.encode()))
    put(chosen, 'os-volumes', s(OS, SYSOS)); put(chosen, 'arm64e-code', (I/'arm64e-code.bin').read_bytes())
    if os.environ.get('UNIXNU_UNIQUE_CHIP_ID'):
        put(chosen, 'unique-chip-id', struct.pack('<Q', int(os.environ['UNIXNU_UNIQUE_CHIP_ID'], 16)))
    if mem_window is not None:
        put(chosen, 'darwinboot-memory-size', struct.pack('<Q', mem_window))
        put(chosen, 'darwinboot-memory-excluded', bytes(16 * 64))
        put(chosen, 'darwinboot-loader-inputs', bytes(64))
    if mem_outside:
        put(chosen, 'darwinboot-memory-outside', bytes(16 * 64))
        put(chosen, 'darwinboot-loader-inputs', bytes(64))
        # UEFI can report the DBI crash-dump area as conventional memory.
        # Keep it out of both the loader's runs and the board's extra runs.
        kept = next((v for n, v, _ in chosen[0] if n == 'darwinboot-memory-outside-kept'), b'')
        put(chosen, 'darwinboot-memory-outside-kept', kept + struct.pack('<QQ', 0xE0000000, 0x00F00000))
    if mem_outside_extra:
        # Only reclaim our own BootShim XNU Payload region (dead after ExitBootServices).
        # Leave UEFI HYP RESERVED (0xB0000000), TZApps Reserved (0xC1800000..0xC6800000),
        # and Guest VM (0xD0000000..0xE0000000) untouched to avoid firmware ownership conflicts.
        extra = [
            (0xF0000000, 0x04000000),  #  64.0 MB (BootShim XNU Payload, dead after ExitBootServices)
        ]
        put(chosen, 'darwinboot-memory-outside-extra', b''.join(struct.pack('<QQ', b, sz) for b, sz in extra))
    if table: put(chosen, 'darwin-file', table.read_bytes())
    lines = [l.split('#')[0].strip() for l in fixups.read_text().splitlines()] if fixups.exists() else []; lines = [l for l in lines if l]
    if baseband:
        sb_drop = [l for l in lines if l.split(',')[-2:] == ['273f2d94', '1f2003d5']]
        assert len(sb_drop) == 1, sb_drop
        lines = [l for l in lines if l not in sb_drop]
        lines += ['CommCenter,1043930,40020037,12000014', 'CommCenter,1124094,40020037,12000014']
        # 21H16 CommCenter: VoLTE uses AP-side AVCRTP (not baseband hardware voice).
        # 0x637144: csel w2, w9, w8, eq (2201881a) -> mov w2, #0 (02008052) for setUsingBaseband:NO.
        # 0x637334: and w2, w25, #0xff (221f0012) -> mov w2, #2 (42008052) for AP PlayAndRecord/VoiceChat audio category.
        lines += ['CommCenter,637144,2201881a,02008052', 'CommCenter,637334,221f0012,42008052']
        # 21H16 CPMSModule: no Apple CPMS agent on SM7325. Use the module's power-config failure cleanup.
        lines.append('dyld_shared_cache_arm64e.21,255acb4,201200b4,e00500b4')
        # 21H16 IconServices: use its nil fallback for the optional equipment query.
        # SpringBoard cannot wait for CommCenter while CommCenter waits for the lock screen.
        lines.append('dyld_shared_cache_arm64e.15,265ea34,0b2d1e95,000080d2')
        # 21H16 libIPTelephony: use AP-side AVCRTP media stack on cellular (UseAPMediaStack).
        # 0x1c406d474 (.21+0x22e9474): cbz w0, +0xc (60000034) -> nop (1f2003d5) so stackType=kRTPStackTypeAVC.
        lines.append('dyld_shared_cache_arm64e.21,22e9474,60000034,1f2003d5')
        # 21H16 libIPTelephony RTPManager::setRTPStackType: keep stackType=1 (kRTPStackTypeAVC) across LTE cell handovers.
        # 0x1c419b928 (.21+0x2417928): mov x20, x2 (f40302aa) -> mov w20, #1 (34008052).
        lines.append('dyld_shared_cache_arm64e.21,2417928,f40302aa,34008052')
        # 21H16 AudioToolbox AQMEIO_HAL::FetchAndLogFrameSize: avoid 0 frame size when HALS has no IO context yet.
        # 0x1a723eff0 (.13+0x5ceff0): ldr w22, [sp, #0x8] (f60b40b9) -> mov w22, #512 (16408052) so VP downlink gets 512.
        lines.append('dyld_shared_cache_arm64e.13,5ceff0,f60b40b9,16408052')
        # 21H16 AudioToolbox AQMEIO_HAL::GetCurrentIOBufferFrameSize: return [x19+0x4c4] set by FetchAndLogFrameSize instead of zeroed stack slot [sp+8].
        # 0x1a72467a4 (.13+0x5d67a4): ldr w0, [sp, #8] (e00b40b9) -> ldr w0, [x19, #0x4c4] (60c644b9).
        lines.append('dyld_shared_cache_arm64e.13,5d67a4,e00b40b9,60c644b9')
        if bbu_log:
            lines += [
                'dyld_shared_cache_arm64e.21,256a430,0904a172,4904a172',  # BootControllerLegacy::printOutput
                'dyld_shared_cache_arm64e.21,2569ed0,0904a172,4904a172',  # BootControllerLegacy::bootModem error
                'dyld_shared_cache_arm64e.17,3ee7474,0904a172,4904a172',  # abm:bbu logger branch 1
                'dyld_shared_cache_arm64e.17,3ee74c8,0904a172,4904a172',  # abm:bbu logger branch 2
                'dyld_shared_cache_arm64e.17,3ee7530,0904a172,4904a172',  # abm:bbu logger branch 3
            ]
        put(chosen, 'coachz-baseband', u(1))
        put(kid(t, 'product'), 'baseband-chipset', s('mav20'))
        bb_props = [('name', s('baseband')), ('compatible', s('baseband,n41')), ('device_type', s('baseband')),
                    ('class', u(3)), ('high-bandwidth-radio', u(1)), ('imeisv', u(0x24)),
                    ('default-options', u(4)), ('device-imei', bytes(32))]
        t[1][:] = [c for c in t[1] if adt.name(c) != 'baseband'] + [([[n, v, 0] for n, v in bb_props], [])]
    assert len(lines) <= 256, len(lines)
    chosen[0][:] = [p for p in chosen[0] if p[0] != 'text-fixups']
    if lines: put(chosen, 'text-fixups', s(*lines))
    for n, v in PRODUCT.items(): put(kid(t, 'product'), n, v)
    t[1][:] = [c for c in t[1] if adt.name(c) != 'buttons'] + [([[n, v, 0] for n, v in BUTTONS], [])]
    m = kid(chosen, 'memory-map'); m[0][:] = [p for p in m[0] if p[0] != 'GpuAddon']
    if gpu: put(m, 'GpuAddon', bytes(16))
    (td/'adt').write_bytes(adt.emit(t))
    toml = (td/'toml').read_text(); args = re.search(r'args = "([^"]*)"', toml)[1].split(); new = {x.split('=')[0] for x in a}
    args = [x for x in args if x.split('=')[0] not in new and x.split('=')[0] not in drop and (gpu or x.split('=')[0] not in ('gpu-addon', 'native-adreno-a6xx'))]
    line = ' '.join(args + ['arm64e-user=1'] + ['sheng-log-reserve=0']*bool(table) + a); assert len(line) <= 1000, len(line)
    (td/'toml').write_text(re.sub(r'args = "[^"]*"', lambda _: f'args = "{line}"', toml))
    files = {'kernel.macho': B/'kernel/kernel.macho', 'kernel.macho.adt': td/'adt', 'kernel.macho.trustcache': gpu[1] if gpu else I/'system/trust/original.bundle', 'scratch-data.img': seed}
    for n in ('kernel.macho', 'kernel.macho.gpuaddon'): subprocess.run(['mdel', '-i', td/'p.img', P+n], capture_output=True)
    if gpu: files['kernel.macho.gpuaddon'] = gpu[0]
    for n, f in files.items(): sh('mcopy', '-o', '-i', td/'p.img', f, P+n)
    sh('mcopy', '-o', '-i', td/'p.img', td/'toml', '::/EFI/UniXNU/unixnu.toml'); shutil.move(td/'p.img', out)
print(out, len(lines), 'fixups;', line)
