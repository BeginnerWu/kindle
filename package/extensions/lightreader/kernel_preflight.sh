#!/bin/sh
# kernel_preflight.sh — read-only safety checks before flashing the IPv6 kernel.
# Does not modify rootfs, modules, or any block device.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
PKG="$DATA/ipv6-kernel"
MODROOT="/lib/modules/3.0.35-lab126"
LOG="$DATA/logs/kernel_preflight.txt"
EXPECT_MD5="d8b660293125525d58bc2bd513c708bc"

mkdir -p "$DATA/logs"
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

{
    echo "=== $(date) ==="
    echo "uid=$(id -u)"
    echo "kernel=$(uname -a)"
    echo "--- mounts ---"
    cat /proc/mounts 2>&1 | grep -E ' / | /mnt/us ' || true
    echo "--- free space ---"
    df / /mnt/us 2>&1 || true

    echo "--- tools ---"
    for t in dd cp cmp md5sum find head mount depmod insmod modprobe; do
        printf '%s: ' "$t"
        command -v "$t" 2>/dev/null || echo MISSING
    done

    echo "--- package ---"
    if [ -f "$PKG/CONFIRM" ]; then
        echo "CONFIRM=present"
    else
        echo "CONFIRM=absent"
    fi
    if [ -f "$PKG/uImage" ]; then
        size=$(wc -c < "$PKG/uImage")
        sum=$(md5sum "$PKG/uImage")
        sum=${sum%% *}
        echo "uImage size=$size md5=$sum expected=$EXPECT_MD5"
        if [ "$sum" = "$EXPECT_MD5" ]; then
            echo "uImage checksum=OK"
        else
            echo "uImage checksum=MISMATCH"
        fi
    else
        echo "uImage MISSING"
    fi
    n_new=$(find "$PKG/modules" -type f -name '*.ko' 2>/dev/null | wc -l)
    echo "package modules count=$n_new"

    echo "--- rootfs init/version ---"
    ls -l /sbin/init /etc/version.txt /etc/inittab 2>&1 || true

    echo "--- module matching (package -> rootfs) ---"
    missing=0
    matched=0
    for ko in $(find "$PKG/modules" -type f -name '*.ko' 2>/dev/null); do
        base=${ko##*/}
        dst=$(find "$MODROOT" -type f -name "$base" 2>/dev/null | head -n 1)
        if [ -n "$dst" ]; then
            matched=$((matched + 1))
            echo "MATCH $base -> $dst"
        else
            missing=$((missing + 1))
            echo "MISSING $base"
        fi
    done
    echo "matched=$matched missing=$missing"

    echo "--- rootfs .ko files not in package ---"
    for ko in $(find "$MODROOT" -type f -name '*.ko' 2>/dev/null); do
        base=${ko##*/}
        if ! find "$PKG/modules" -type f -name "$base" 2>/dev/null | grep -q .; then
            echo "KEEP $ko"
        fi
    done

    echo "--- package module vermagic ---"
    if command -v modinfo >/dev/null 2>&1; then
        modinfo "$PKG/modules/drivers/video/mxc/mxc_epdc_fb.ko" 2>/dev/null \
            | grep -E '^(filename|vermagic):' || true
    else
        echo "modinfo not available"
    fi
    echo "preflight complete"
} > "$LOG" 2>&1

sh "$DIR/showfile.sh" "$LOG" 80
