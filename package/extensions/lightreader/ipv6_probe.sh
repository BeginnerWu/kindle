#!/bin/sh
# ipv6_probe.sh — prototype direct-IPv6 feasibility probe.
# Runs the user-space AF_PACKET + lwIP stack and shows the result on screen.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
OUT="$DATA/logs/ipv6_probe.txt"
BIN="$DIR/bin/ipv6_probe"

mkdir -p "$DATA/logs"

[ -x "$BIN" ] || chmod 755 "$BIN" 2>/dev/null || true
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

{
    echo "=== $(date) ==="
    "$BIN" "${1:-books.wuadrian.top}" "${2:-1006}" "${3:-wlan0}"
} > "$OUT" 2>&1

sh "$DIR/showfile.sh" "$OUT" 40
