#!/bin/bash
# pack.sh OUT [ARG...]: the iPhone system's boot image (the iPad's payload volume is put back). data-reset=1 starts its Data over. FILE='TABLE SEED': the system is in a file (FilePartition.h)
cd "$(cd "$(dirname "$0")/../.." && pwd)" || exit 1
o=$1; shift; B=UniXNU/out/zijin/ipados-17.7.11-21H461/zijin16k
[ -n "$o" ] || { echo "usage: pack.sh OUT [ARG...]" >&2; exit 1; }
python3 ios17/tools/payload.py ios17/system/payload.img --gpu system/gpu/gpu.addon ios17/system/trust/gpu.bundle ${FILE:+--file $FILE} "$@" || exit 1
BK=$(mktemp -d /tmp/pack17-ipad.XXXXXX) || exit 1
swapped=0
abort_rc=0
tmp_out="$o.tmp.$$"
restore() {
  local rr=0
  if [ "$swapped" -eq 1 ]; then
    if [ ! -f "$BK/payload.img" ] || ! cp "$BK/payload.img" "$B/payload/payload.img" || ! cmp -s "$BK/payload.img" "$B/payload/payload.img"; then
      echo "pack.sh: failed to restore $B/payload/payload.img (backup kept at $BK)" >&2
      rr=1
    fi
    if [ ! -f "$BK/payload.json" ] || ! cp "$BK/payload.json" "$B/payload/payload.json" || ! cmp -s "$BK/payload.json" "$B/payload/payload.json"; then
      echo "pack.sh: failed to restore $B/payload/payload.json (backup kept at $BK)" >&2
      rr=1
    fi
    if [ "$rr" -ne 0 ]; then
      return "$rr"
    fi
    swapped=0
  fi
  rm -rf "$BK"
  return 0
}
on_exit() {
  local rc=$?
  [ "$abort_rc" -ne 0 ] && rc=$abort_rc
  trap - EXIT INT TERM HUP
  rm -f "$tmp_out"
  restore || rc=1
  exit "$rc"
}
trap 'abort_rc=130; exit 130' INT
trap 'abort_rc=143; exit 143' TERM
trap 'abort_rc=129; exit 129' HUP
trap on_exit EXIT
cp "$B/payload/payload.img" "$BK/payload.img" && cmp -s "$B/payload/payload.img" "$BK/payload.img" && \
  cp "$B/payload/payload.json" "$BK/payload.json" && cmp -s "$B/payload/payload.json" "$BK/payload.json" || exit 1
swapped=1
cp ios17/system/payload.img "$B/payload/payload.img" || exit 1
{ host-tools/unixnu.sh defconfig zijin16k_defconfig > /dev/null && \
  host-tools/unixnu.sh bootimg --fd "$PWD/uefi-zijin/Build/zijinPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd" --dtb "$PWD/uefi-zijin/Resources/DTBs/zijin.dtb"; } > /tmp/pay17.log 2>&1
r=$?
restore || exit 1
[ "$r" -eq 0 ] || { tail -5 /tmp/pay17.log; exit "$r"; }
cp "$B/boot/boot.img" "$tmp_out" && cmp -s "$B/boot/boot.img" "$tmp_out" && mv -f "$tmp_out" "$o" && ls -la "$o"
