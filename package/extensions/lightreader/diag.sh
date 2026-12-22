#!/bin/sh
# Temporary field diagnostics launcher (KUAL menu entry).
set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}

mkdir -p "$DATA/cache" "$DATA/tmp"
chmod 755 "$DIR/bin/lightreader" 2>/dev/null || true

export LD_LIBRARY_PATH="$DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export HOME="$DATA"
export TMPDIR="$DATA/tmp"
export LR_DATA="$DATA"
export LR_ROOT="$DIR"

OUT="$DATA/diag.txt"
rm -f "$OUT"
"$DIR/bin/lightreader" --diag "$OUT"
rc=$?

if command -v eips >/dev/null 2>&1; then
    eips -c 2>/dev/null || true
    if [ "$rc" -eq 0 ]; then
        eips 1 2 "Diagnostics saved: lightreader/diag.txt" 2>/dev/null || true
        eips 1 4 "Copy it to PC and send back." 2>/dev/null || true
    else
        eips 1 2 "Diagnostics failed rc=$rc" 2>/dev/null || true
        eips 1 4 "Check lightreader/diag.txt" 2>/dev/null || true
    fi
    eips -f 2>/dev/null || true
fi
exit "$rc"
