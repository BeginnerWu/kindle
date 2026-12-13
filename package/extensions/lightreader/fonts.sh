#!/bin/sh
# fonts.sh — list the font files the reader can use, and show the result.
#
# The app ships no font: a CJK TrueType face is 10–20 MB and the firmware
# already carries one. This tells us which paths exist on the device.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
OUT="$DATA/logs/fonts.txt"
BIN="$DIR/bin/lightreader"

mkdir -p "$DATA/logs"

[ -x "$BIN" ] || chmod 755 "$BIN" 2>/dev/null || true
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

{
    echo "=== $(date) ==="
    "$BIN" --fonts
} > "$OUT" 2>&1

sh "$DIR/showfile.sh" "$OUT" 26
