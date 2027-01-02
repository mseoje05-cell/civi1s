#!/bin/bash
# addon.sh: the GPU addon (host-tools/gpu-addon.sh, both systems' use it) and the iPhone system's trust bundle with its components
set -o pipefail
cd "$(dirname "$0")/../.." || exit 1; O=system/gpu; h() { codesign -d -vvv "$1" 2>&1 | sed -n 's/^CDHash=//p'; }
W="ios17/wallpaper/7565.iOS_17-375w-812h@3x~iphone.wallpaper/7565.iOS_17_Background-375w-812h@3x~iphone.ca/assets"
missing=0
for state in Lock Home Sleep; do
  for mode in Light Dark; do
    f="$W/$state $mode.webp"
    if [ ! -s "$f" ]; then
      echo "addon.sh: missing or empty wallpaper asset: $f" >&2
      missing=1
    fi
  done
done
[ "$missing" -eq 0 ] || exit 1
WALLPAPER=ios17/wallpaper bash host-tools/gpu-addon.sh > /tmp/addon.log 2>&1 || { tail -5 /tmp/addon.log; exit 1; }
python3 UniXNU/scripts/trust-append-module.py ios17/system/trust/original.bundle ios17/system/trust/gpu.bundle \
  $(python3 -c "import json;t=json.load(open('refs/t733-core/build/adreno-metal-plugin/trust.json'));print(t['cdhash'],t['turnip_cdhash'])") \
  $(h $O/hal/ZijinAudio.driver/ZijinAudio) $(h $O/startup/aggregated) $(h $O/trollstore/TrollStore.app/TrollStore) | tail -1
