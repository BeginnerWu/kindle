#!/bin/sh
# lightreader — KUAL launcher
#
# KUAL starts this script with the current directory set to the extension
# folder, but do not rely on it: resolve from $0 instead.
#
# Layout (installed):
#   /mnt/us/extensions/lightreader/   code, libs, assets
#     lightreader.sh  bin/  lib/  assets/
#   /mnt/us/lightreader/              writable data (survives upgrades)
#     config.ini  state.db  cache/  logs/  tmp/

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
LOG="$DATA/logs/app.log"

mkdir -p "$DATA/logs" "$DATA/cache" "$DATA/tmp"

# /mnt/us is a FAT partition: do not rely on stored exec bits.
[ -x "$DIR/bin/lightreader" ] || chmod 755 "$DIR/bin/lightreader" 2>/dev/null || true
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

# Seed the bundled sample so the reader has something to draw before the
# server is configured. Never overwrite a file the user has edited.
if [ ! -f "$DATA/sample.txt" ] && [ -f "$DIR/sample.txt" ]; then
    cp "$DIR/sample.txt" "$DATA/sample.txt" 2>/dev/null || true
fi

# Same for config.ini: one-time copy, then the user owns it.
if [ ! -f "$DATA/config.ini" ] && [ -f "$DIR/config.ini.example" ]; then
    cp "$DIR/config.ini.example" "$DATA/config.ini" 2>/dev/null || true
fi

export LD_LIBRARY_PATH="$DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export HOME="$DATA"
export TMPDIR="$DATA/tmp"
export LR_DATA="$DATA"
export LR_ROOT="$DIR"

# Keep the screensaver from covering the reader while it runs.
PREV_SS=$(lipc-get-prop com.lab126.powerd preventScreenSaver 2>/dev/null || true)
lipc-set-prop com.lab126.powerd preventScreenSaver 1 2>/dev/null || true

restore_screensaver() {
    if [ -n "${PREV_SS:-}" ]; then
        lipc-set-prop com.lab126.powerd preventScreenSaver "$PREV_SS" 2>/dev/null || true
    else
        lipc-set-prop com.lab126.powerd preventScreenSaver 0 2>/dev/null || true
    fi
}
trap restore_screensaver EXIT HUP INT TERM

{
    echo "=== $(date) ==="
    echo "root=$DIR data=$DATA"
} >> "$LOG"

"$DIR/bin/lightreader" "$@" >> "$LOG" 2>&1
rc=$?

if [ "$rc" -ne 0 ]; then
    sh "$DIR/showfile.sh" "$LOG" 2>/dev/null || true
fi

exit "$rc"
