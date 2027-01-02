#!/bin/bash
# system/gpu/gpu.addon (Metal plugin, Turnip, PNG wallpaper, sound plug-in, TrollStore) and system/gpu/trust.bundle (Apple's trust modules plus the plugin's CDHashes)
cd "$(dirname "$0")/.." || exit 1
export ADRENO_PLUGIN_DIR=$PWD/refs/t733-core/build/adreno-metal-plugin PATH="$PWD/host-tools/bin:$PATH"
O=system/gpu; mkdir -p $O/markers; rm -f $O/plugin.addon $O/gpu.addon
printf '21H461-srgb-bgra8-1\n' > $O/markers/NativeAdrenoMetal.display-policy
# the sound output device, a plug-in of the audio server (and next to it, from system/haptic/tunings, the haptic server's preset)
A=$O/hal/ZijinAudio.driver; mkdir -p $A; cp UniXNU-zijin/hal/Info.plist $A/
clang -target arm64-apple-ios17.0 -isysroot "${UNIXNU_KERNEL_SDK:?set UNIXNU_KERNEL_SDK}" -O2 -Wno-multichar -DHAKIOS_IOS27 -bundle \
  -framework CoreFoundation -framework IOKit -o $A/ZijinAudio UniXNU-zijin/hal/ZijinAudio.c && \
codesign --force --sign - --pagesize 4096 --identifier org.zijin.audio $A || exit 1
# TrollStore and its helper, which launchd starts at boot in place of aggregated
bash trollstore/build.sh > /tmp/trollstore.log 2>&1 || { tail -5 /tmp/trollstore.log; exit 1; }
python3 host-tools/gpu-nothrow.py && \
python3 UniXNU/scripts/make-gpu-addon.py --publish --no-daemon --wallpaper ${WALLPAPER:-system/wallpaper} $O/plugin.addon && \
MODEM_DIR=(); [ -d "$O/modem" ] && MODEM_DIR=(firmware/modem $O/modem)
BB_DIR=(); [ -d "$O/baseband" ] && BB_DIR=(baseband $O/baseband)
python3 UniXNU/scripts/addon-add-dir.py $O/plugin.addon $O/gpu.addon addons $O/markers firmware/wifi $O/wifi firmware/adsp $O/adsp firmware/adsp system/sensors/files firmware/video $O/video hal $O/hal hal system/haptic/tunings trollstore $O/trollstore startup $O/startup "${MODEM_DIR[@]}" "${BB_DIR[@]}" && \
python3 UniXNU/scripts/trust-append-module.py system/trust/original-static-system.bundle $O/trust.bundle \
  $(python3 -c "import json;t=json.load(open('$ADRENO_PLUGIN_DIR/trust.json'));print(t['cdhash'],t['turnip_cdhash'])") \
  $(codesign -d -vvv $A 2>&1 | sed -n 's/^CDHash=//p') $(codesign -d -vvv $O/startup/aggregated 2>&1 | sed -n 's/^CDHash=//p') $(codesign -d -vvv $O/trollstore/TrollStore.app/TrollStore 2>&1 | sed -n 's/^CDHash=//p') && ls -la $O
