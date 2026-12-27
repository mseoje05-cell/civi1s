#!/bin/bash
set -eu
B=$(cd "$(dirname "$0")/.." && pwd)
export PATH="$B/host-tools/bin:$PATH" LC_ALL=C
export UNIXNU_IPSW="${UNIXNU_IPSW:-$B/ipsw/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw}"
export UNIXNU_UEFI="$B/uefi-zijin"
cd "$B/UniXNU"
exec python3 unixnu "$@" -D "$B/UniXNU-zijin"
