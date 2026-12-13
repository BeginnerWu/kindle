#!/bin/sh
# probe.sh — run the bring-up probe, keep a log, and show it on screen.
# Used by the KUAL menu entry "设备探针（写入日志）".

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
OUT="$DATA/logs/probe.txt"
BIN="$DIR/bin/lightreader"

mkdir -p "$DATA/logs"

# /mnt/us is a FAT partition: do not rely on stored exec bits.
[ -x "$BIN" ] || chmod 755 "$BIN" 2>/dev/null || true
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

{
    echo "=== $(date) ==="
    "$BIN" --probe
} > "$OUT" 2>&1

sh "$DIR/showfile.sh" "$OUT" 22
