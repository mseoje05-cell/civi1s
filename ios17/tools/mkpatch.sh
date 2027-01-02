#!/bin/bash
# mkpatch.sh: the edits made again over the copies in /tmp/a64e/a, and the board's patch written from the difference
cd "$(cd "$(dirname "$0")/../.." && pwd)" || exit 1; python3 -I ios17/tools/a64e_edit.py >/dev/null && python3 -I - <<'P'
import re,subprocess
d=subprocess.run(['diff','-ruN','a','b'],cwd='/tmp/a64e',capture_output=True,text=True).stdout
d=re.sub(r'(?m)^diff .*\n','',d); d=re.sub(r'(?m)^(---|\+\+\+) ([ab]/\S+)\t.*$',r'\1 \2',d); d=d.replace('--- a/osfmk/arm64/a64emu.c\n','--- /dev/null\n')
open('UniXNU-zijin/patches/xnu/arm64e-without-pac.patch','w').write(d); print(d.count('\n'),'lines')
P
