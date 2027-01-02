#!/bin/bash
# kernel.sh: the kernel (both systems' use it); one line on how it went
cd "$(cd "$(dirname "$0")/../.." && pwd)" || exit 1
{ host-tools/unixnu.sh defconfig zijin16k_defconfig && host-tools/unixnu.sh kernel -j 8; } > /tmp/ios17-build.log 2>&1
r=$?
if [ "$r" -ne 0 ]; then
  grep -h 'error: ' UniXNU/out/zijin/*/zijin16k/logs/kernel.log 2>/dev/null | grep -v 'scratch\|IOLog' | sed 's#/Users.*xnu-work/##' | cut -c1-220 | tail
  echo "exit $r"
  exit "$r"
fi
echo "exit 0"
shasum -a 256 UniXNU/out/zijin/ipados-17.7.11-21H461/zijin16k/kernel/kernel.macho | cut -c1-16
