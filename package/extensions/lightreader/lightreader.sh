#!/bin/sh
# lightreader — KUAL launcher
#
# KUAL starts this script with the current directory set to the extension
# folder, but do not rely on it: resolve from $0 instead.
#
# Layout (installed):
#   /mnt/us/extensions/lightreader/   code, libs, assets
#     lightreader.sh  bin/  assets/
#   /mnt/us/lightreader/              writable data
#     config.ini  cache/  tmp/

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}

mkdir -p "$DATA/cache" "$DATA/tmp"

# /mnt/us is a FAT partition: do not rely on stored exec bits.
[ -x "$DIR/bin/lightreader" ] || chmod 755 "$DIR/bin/lightreader" 2>/dev/null || true

# Seed config.ini once, then the user owns it. An edited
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

gui_stop
while :; do
    "$DIR/bin/lightreader"
    rc=$?
    # 42 = "restart in place" (quick settings -> 重新启动轻阅读). Keep the
    # Kindle UI stopped and relaunch immediately; no GUI bounce.
    if [ "$rc" -eq 42 ]; then
        continue
    fi
    break
done
# When started by the optional P4 upstart job, leaving the reader (for example
# "返回 Kindle") must not immediately trigger the job again in the same boot.
if [ "${LR_AUTOSTART:-0}" = "1" ]; then
    : > /tmp/lightreader-autostart-done 2>/dev/null || true
fi
gui_start

exit "$rc"
