#!/bin/bash
# Explicit installation only. Magisk's action button subsequently selects the verified slot.
set -euo pipefail
[ "$#" = 3 ] && [ "$3" = --write-boot-a ] || { echo "Usage: $0 ADB_SERIAL PHONE_DIR --write-boot-a"; exit 2; }
serial=$1
script=$(cd "$(dirname "$0")/.." && pwd)/dualboot/module/action.sh
cd "$2"
expected=$(awk 'NR==1 {print $1}' boot-ios17.sha256)
[[ "$expected" =~ ^[0-9a-f]{64}$ ]] && [ "$(shasum -a 256 boot-ios17.img | cut -d' ' -f1)" = "$expected" ] || { echo 'iOS 17 image mismatch'; exit 1; }
module=/data/adb/modules/unixnu_dualboot/action.sh
remote=$(adb -s "$serial" shell "su -c 'sha256sum $module'" | cut -d' ' -f1)
[ "$remote" = "$(shasum -a 256 "$script" | cut -d' ' -f1)" ] || { echo 'Install this branch’s Magisk module and reboot before writing boot_a'; exit 1; }
adb -s "$serial" push boot-ios17.img /data/local/tmp/zijin-ios17.img
adb -s "$serial" shell "su -c 'sh $module install $expected'"
adb -s "$serial" shell "su -c 'sh $module check'"
