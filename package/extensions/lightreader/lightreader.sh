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

SHOW_LOG=0
for arg in "$@"; do
    [ "$arg" = "--api" ] && SHOW_LOG=1
done

mkdir -p "$DATA/logs" "$DATA/cache" "$DATA/tmp"

# Keep app.log bounded: /mnt/us is a small FAT partition and every run appends.
# Trimming to the last 600 lines keeps a couple of sessions of history.
if [ -f "$LOG" ]; then
    LOG_SIZE=$(wc -c < "$LOG" 2>/dev/null | tr -d ' ')
    case ${LOG_SIZE:-0} in
        ''|*[!0-9]*) LOG_SIZE=0 ;;
    esac
    if [ "$LOG_SIZE" -gt 262144 ]; then
        tail -n 600 "$LOG" > "$DATA/logs/app.log.tmp" 2>/dev/null \
            && mv "$DATA/logs/app.log.tmp" "$LOG"
    fi
fi

# /mnt/us is a FAT partition: do not rely on stored exec bits.
[ -x "$DIR/bin/lightreader" ] || chmod 755 "$DIR/bin/lightreader" 2>/dev/null || true
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

# Seed the bundled sample so the reader has something to draw before the
# server is configured. Never overwrite a file the user has edited.
if [ ! -f "$DATA/sample.txt" ] && [ -f "$DIR/sample.txt" ]; then
    cp "$DIR/sample.txt" "$DATA/sample.txt" 2>/dev/null || true
fi

# Same for config.ini: one-time copy, then the user owns it. An edited
# config.ini left next to the example (where people naturally put it) wins over
# the blank example, so that the obvious file actually does something.
if [ ! -f "$DATA/config.ini" ]; then
    if [ -f "$DIR/config.ini" ]; then
        cp "$DIR/config.ini" "$DATA/config.ini" 2>/dev/null || true
    elif [ -f "$DIR/config.ini.example" ]; then
        cp "$DIR/config.ini.example" "$DATA/config.ini" 2>/dev/null || true
    fi
fi

export LD_LIBRARY_PATH="$DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export HOME="$DATA"
export TMPDIR="$DATA/tmp"
export LR_DATA="$DATA"
export LR_ROOT="$DIR"

# ---- display ownership -------------------------------------------------
#
# The Kindle framework keeps painting the home/store page into /dev/fb0 while
# a KUAL script runs. Page turns then mixed its image with ours, and the top
# strip it owns was never refreshed by a partial update. So the GUI job is
# stopped for as long as the reader owns the screen and started again on exit.
#
# Stopping that job SIGTERMs its process group, and this script is in that
# group when KUAL launched it, so TERM is ignored until the job is gone.

INIT=sysv
[ -x /sbin/initctl ] && INIT=upstart

GUI_JOB=""
GUI_STOPPED=0

if [ "$INIT" = upstart ]; then
    for job in lab126_gui framework; do
        if initctl status "$job" >/dev/null 2>&1; then
            GUI_JOB=$job
            break
        fi
    done
fi

PREV_SS=$(lipc-get-prop com.lab126.powerd preventScreenSaver 2>/dev/null || true)
lipc-set-prop com.lab126.powerd preventScreenSaver 1 2>/dev/null || true

gui_start() {
    [ "$GUI_STOPPED" = 1 ] || return 0
    GUI_STOPPED=0
    if [ -n "$GUI_JOB" ]; then
        ( cd / && initctl start "$GUI_JOB" ) >/dev/null 2>&1 || true
    elif [ -x /etc/init.d/framework ]; then
        ( cd / && /etc/init.d/framework start ) >/dev/null 2>&1 || true
    fi
}

cleanup() {
    gui_start
    if [ -n "${PREV_SS:-}" ]; then
        lipc-set-prop com.lab126.powerd preventScreenSaver "$PREV_SS" 2>/dev/null || true
    else
        lipc-set-prop com.lab126.powerd preventScreenSaver 0 2>/dev/null || true
    fi
}

trap cleanup EXIT HUP INT TERM

gui_stop() {
    [ "$GUI_STOPPED" = 1 ] && return 0
    trap '' TERM
    if [ -n "$GUI_JOB" ]; then
        initctl stop "$GUI_JOB" >/dev/null 2>&1 && GUI_STOPPED=1
    elif [ -x /etc/init.d/framework ]; then
        /etc/init.d/framework stop >/dev/null 2>&1 && GUI_STOPPED=1
    fi
    # Wait until the job leaves "start/running", then one more second so its
    # last frame (a black screen, per the job's stop script) has settled
    # before we paint page one over it.
    n=0
    while [ "$n" -lt 10 ]; do
        if [ -z "$GUI_JOB" ]; then
            break
        fi
        if ! initctl status "$GUI_JOB" 2>/dev/null | grep -q "start/running"; then
            break
        fi
        sleep 1
        n=$((n + 1))
    done
    sleep 1
    trap cleanup HUP INT TERM
}

{
    echo "=== $(date) ==="
    echo "root=$DIR data=$DATA"
    if [ -f "$DATA/config.ini" ]; then
        echo "config=$DATA/config.ini ($(wc -c < "$DATA/config.ini" 2>/dev/null) bytes)"
    else
        echo "config=$DATA/config.ini MISSING"
    fi
} >> "$LOG"

# Where this run's output starts. The on-screen view shows only this run: the
# file begins with the very first launch ever, so its first lines are stale by
# the second start and photographing them says nothing about what just failed.
LOG_FROM=$(wc -c < "$LOG" 2>/dev/null | tr -d ' ')
case ${LOG_FROM:-0} in
    ''|*[!0-9]*) LOG_FROM=0 ;;
esac

gui_stop
if [ "$GUI_STOPPED" = 1 ]; then
    echo "gui: stopped ${GUI_JOB:-framework}" >> "$LOG"
else
    echo "gui: could not stop the system UI; page turns may mix with it" >> "$LOG"
fi

"$DIR/bin/lightreader" "$@" >> "$LOG" 2>&1
rc=$?

if [ "$rc" -ne 0 ] || [ "$SHOW_LOG" = 1 ]; then
    # Keep the log on screen long enough to photograph: the GUI is still
    # stopped, so nobody will paint over it until the timer expires.
    echo "gui: reader exited $rc, showing the log" >> "$LOG"
    tail -c "+$((LOG_FROM + 1))" "$LOG" > "$DATA/logs/last-run.log" 2>/dev/null \
        || cp "$LOG" "$DATA/logs/last-run.log" 2>/dev/null || true
    {
        echo "log: /mnt/us/lightreader/logs/app.log"
        echo "--- this run ---"
        cat "$DATA/logs/last-run.log" 2>/dev/null
    } > "$DATA/logs/screen.log"
    sh "$DIR/showfile.sh" "$DATA/logs/screen.log" 30 tail 2>/dev/null || true
    sleep 20
fi

gui_start
if [ "$GUI_STOPPED" = 1 ]; then
    echo "gui: started ${GUI_JOB:-framework}" >> "$LOG"
fi

exit "$rc"
