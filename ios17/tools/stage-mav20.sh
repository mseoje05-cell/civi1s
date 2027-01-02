#!/bin/bash
# Build RAM-only staging images after the regular --baseband payload has installed the small Mav20 files.
cd "$(dirname "$0")/../.." || exit 1
set -e
d=$(mktemp -d /tmp/zijin-mav.XXXXXX)
echo "$d"
mcopy -s -i ios17/system/payload.img ::/EFI "$d"
for part in bbcfg qdsp6sw; do
python3 - "$d" "$part" <<'PY'
from pathlib import Path
import zipfile,io,runpy,sys
d=Path(sys.argv[1]); name=sys.argv[2]+'.mbn'
with zipfile.ZipFile("ios17/ipsw/iPhone13,1_17.7_21H16.ipsw") as z:
 b=zipfile.ZipFile(io.BytesIO(z.read(next(n for n in z.namelist() if 'Mav20' in n and n.endswith('bbfw')))))
 f=b.read(name)
 print(name,len(f))
 runpy.run_path('UniXNU/scripts/addon-add-dir.py')['write'](d/'EFI/UniXNU/Payloads/kernel.macho.gpuaddon',[('baseband/Mav20/'+name,0o644,f)])
PY
mformat -i "$d/$part.img" -C -T 204800 -v ZIJINESP -N 0x53484e47 ::
mcopy -s -i "$d/$part.img" "$d/EFI" ::
host-tools/unixnu.sh bootimg --ramdisk "$d/$part.img" --fd "$PWD/uefi-zijin/Build/zijinPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd" --dtb "$PWD/uefi-zijin/Resources/DTBs/zijin.dtb" -o "$d/stage-$part.img"
done
