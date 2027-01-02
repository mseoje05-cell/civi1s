#!/bin/bash
# write.sh IMAGE: from the running Android (slot b) IMAGE to the start of the darwin partition, and read back. It replaces the system that is there: ask the user first.
D=/dev/block/sda34; [ -f "$1" ] || exit 1; S=$(stat -f %z "$1")
[ "$(adb shell "getprop ro.product.device; getprop ro.boot.slot_suffix; su -c 'cat /sys/class/block/sda34/start /sys/class/block/sda34/size; readlink /dev/block/by-name/darwin; mount | grep -c sda34'" | tr -d '\r' | tr '\n' ' ')" = "zijin _b 327090176 167772120 $D 0 " ] || { echo "not the darwin partition of zijin on slot b"; exit 1; }
[ $((S%4096)) = 0 ] && [ "$S" -lt 16000000000 ] || exit 1
date +%T; adb shell -T "su -c 'dd of=$D bs=1048576 conv=fsync'" < "$1" || exit 1
date +%T
shasum -a 256 "$1" > /tmp/write-a.txt & p1=$!
adb shell "su -c 'echo 3 > /proc/sys/vm/drop_caches; head -c $S $D | sha256sum'" > /tmp/write-b.txt & p2=$!
wait "$p1" || { wait "$p2" 2>/dev/null; echo "local sha256 failed" >&2; exit 1; }
wait "$p2" || { echo "device readback sha256 failed" >&2; exit 1; }
HA=$(cut -c1-64 /tmp/write-a.txt)
HB=$(cut -c1-64 /tmp/write-b.txt)
printf '%s\n%s\n' "$HA" "$HB"; date +%T
if [ "${#HA}" -eq 64 ] && [ "$HA" = "$HB" ]; then
  echo "written and read back the same"
else
  echo "DIFFERENT" >&2
  exit 1
fi
