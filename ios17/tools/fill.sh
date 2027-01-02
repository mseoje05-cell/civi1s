#!/bin/bash
# fill.sh check|put TABLE [IMAGE]: from the running Android, the file `room` made on the iPadOS Data volume (runs.c): check its marks, or write IMAGE into it
# and read it back. Only blocks that bear the file's marks are written. Ask the user before `put`.
cd "$(dirname "$0")/../.." || exit 1
clang --target=aarch64-linux-gnu -ffreestanding -fno-stack-protector -fno-builtin -O2 -c ios17/tools/runs.c -o /tmp/runs.o && host-tools/bin/ld.lld -static -o /tmp/runs /tmp/runs.o || exit 1
D=/dev/block/sda34 T=/data/local/tmp
[ "$(adb shell getprop ro.product.device | tr -d '\r')" = zijin ] || { echo "no zijin in Android"; exit 1; }
[ "$(adb shell "su -c 'cat /sys/class/block/sda34/start /sys/class/block/sda34/size; readlink /dev/block/by-name/darwin'" | tr -d '\r' | tr '\n' ' ')" = "327090176 167772120 $D " ] || { echo "sda34 is not the darwin partition"; exit 1; }
adb push /tmp/runs "$2" $T/ > /dev/null; t=$T/$(basename "$2"); adb shell chmod 755 $T/runs
if [ "$1" = check ]; then adb shell "su -c '$T/runs check $D $t'"; exit; fi
[ "$1" = put ] && [ -f "$3" ] || exit 1
adb shell -T "su -c '$T/runs put $D $t'" < "$3" || exit 1
a=$(shasum -a 256 "$3" | cut -d' ' -f1); b=$(adb shell "su -c '$T/runs cat $D $t $(stat -f %z "$3") | sha256sum'" | cut -d' ' -f1); echo "$a"; echo "$b"; [ "$a" = "$b" ] && echo same
