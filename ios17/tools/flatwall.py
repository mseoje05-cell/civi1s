#!/usr/bin/env python3
"""flatwall.py: ios17/wallpaper, the default wallpaper of an iPhone 12 mini with one flat picture for each of its states instead of nine layers as large as the screen, one of
them over the other (some 30 million pixels a frame; the notification centre draws it three times). The pictures are flatwall.m's, of Apple's own package on the mounted system."""
import re, shutil, subprocess, tempfile
from pathlib import Path
R = Path(__file__).resolve().parents[2]; N = '7565.iOS_17-375w-812h@3x~iphone.wallpaper'; P = '7565.iOS_17_%s-375w-812h@3x~iphone.ca'; W, H = 1240, 2680
S = R/'ios17/mnt-os/Library/Wallpaper/Collections/iOS_17~iphone.wallpaperCollection/Wallpapers'/N; O = R/'ios17/wallpaper'/N
run = lambda *a: subprocess.run([str(x) for x in a], check=True, capture_output=True)
with tempfile.TemporaryDirectory() as t:
    t = Path(t); run('clang', '-fobjc-arc', '-O1', '-framework', 'Cocoa', '-framework', 'QuartzCore', '-framework', 'Metal', '-o', t/'flatwall', R/'ios17/tools/flatwall.m')
    for k in ('Background', 'Floating'):
        (t/k/'assets').mkdir(parents=True)
        for f in (S/(P % k)).glob('*.*ml'): (t/k/f.name).write_bytes(f.read_bytes())
        for f in (S/(P % k)/'assets').glob('*.HEIC'): run('sips', '-f', 'vertical', '-s', 'format', 'png', f, '--out', t/'a.png'); (t/'a.png').rename(t/k/'assets'/f.name)
        shutil.rmtree(O/(P % k)/'assets', ignore_errors=True)
    A = O/(P % 'Background')/'assets'; A.mkdir()
    for s in ('Lock', 'Home', 'Sleep'):
        for c in ('Light', 'Dark'):
            n = '%s PortraitUp %s' % (s, c); run(t/'flatwall', t, W, H, n, t/'Background', t/'Floating'); run('cwebp', '-q', '92', '-m', '6', '-sharp_yuv', t/(n+'.png'), '-o', A/('%s %s.webp' % (s, c)))
names = re.findall(r'<LKState name="([^"]+)"', (S/(P % 'Background')/'main.caml').read_text())
img = lambda n, k='value': '<{0} type="CGImage" relativePath="/assets/{1}%20{2}.webp" src="assets/{1}%20{2}.webp"/>'.format(k, n.split()[0], n.split()[2])
def caml(k, sub, st, tr): (O/(P % k)/'main.caml').write_text('''<?xml version="1.0" encoding="UTF-8"?>

<caml xmlns="http://www.apple.com/CoreAnimation/1.0">
  <CALayer allowsEdgeAntialiasing="0" allowsGroupOpacity="1" bounds="0 0 3066 3066" contentsFormat="RGBA8" name="_%s" position="2000 2000">
    <sublayers>%s</sublayers>
    <states>
%s    </states>
    <stateTransitions>
%s    </stateTransitions>
  </CALayer>
</caml>
''' % (k.upper(), sub, st, tr))
caml('Background', '\n      <CALayer id="#1" allowsEdgeAntialiasing="0" bounds="0 0 %d %d" contentsFormat="RGBA8" name="Flat" opaque="1" position="1533 1533">%s</CALayer>\n    ' % (W, H, img('Lock PortraitUp Light', 'contents')),
     ''.join('      <LKState name="%s"><elements><LKStateSetValue targetId="#1" keyPath="contents">%s</LKStateSetValue></elements></LKState>\n' % (n, img(n)) for n in names),
     ''.join('      <LKStateTransition fromState="*" toState="%s"><elements><LKStateTransitionElement key="contents" targetId="#1"><animation type="CABasicAnimation" keyPath="contents" duration="0.5" timingFunction="easeInEaseOut"/></LKStateTransitionElement></elements></LKStateTransition>\n' % n for n in names))
caml('Floating', '', ''.join('      <LKState name="%s"><elements/></LKState>\n' % n for n in names), '')
for k in ('Background', 'Floating'): run('xmllint', '--noout', O/(P % k)/'main.caml')
print(len(names), 'states;', ', '.join('%s %d KB' % (f.name, f.stat().st_size//1024) for f in sorted(A.iterdir())))
