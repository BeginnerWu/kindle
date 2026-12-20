#!/bin/sh
# kernel_backup.sh — export kernel config and raw boot/kernel blocks to
# /mnt/us/lightreader/backup/ for off-device safekeeping. Read-only with
# respect to kernel and boot partitions; only writes into user storage.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
BACKUP="$DATA/backup"
LOG="$DATA/logs/kernel_backup.txt"
INFO="$BACKUP/info.txt"

mkdir -p "$DATA/logs" "$BACKUP"
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

{
    echo "=== $(date) ==="
    echo "backup_dir=$BACKUP"

    {
        echo "uname: $(uname -a 2>&1)"
        echo "proc_version: $(cat /proc/version 2>&1)"
        echo "version_txt: $(cat /etc/version.txt 2>&1)"
        echo "cmdline: $(cat /proc/cmdline 2>&1)"
        echo "--- /proc/partitions ---"
        cat /proc/partitions 2>&1 || true
        echo "--- /dev/mmcblk* ---"
        ls -l /dev/mmcblk* 2>&1 || true
        echo "--- /proc/mtd ---"
        cat /proc/mtd 2>&1 || true
        echo "--- /proc/config.gz ---"
        ls -l /proc/config.gz 2>&1 || true
    } > "$INFO" 2>&1

    if [ -r /proc/config.gz ]; then
        cp /proc/config.gz "$BACKUP/kernel-config.gz"
        echo "config: copied $(wc -c < "$BACKUP/kernel-config.gz" 2>/dev/null) bytes"
    else
        echo "config: /proc/config.gz missing or unreadable"
    fi

    echo "mmcblk0 prefix 32MiB (kernels + boot config):"
    if dd if=/dev/mmcblk0 of="$BACKUP/mmcblk0-prefix32m.bin" \
          bs=1024 count=32768 2>/dev/null; then
        echo "  ok $(wc -c < "$BACKUP/mmcblk0-prefix32m.bin" 2>/dev/null) bytes"
    else
        echo "  FAILED"
    fi

    for part in mmcblk0boot0 mmcblk0boot1; do
        if [ -r "/dev/$part" ]; then
            echo "$part:"
            if dd if="/dev/$part" of="$BACKUP/$part.bin" bs=1024 2>/dev/null; then
                echo "  ok $(wc -c < "$BACKUP/$part.bin" 2>/dev/null) bytes"
            else
                echo "  FAILED"
            fi
        else
            echo "$part: not present/unreadable"
        fi
    done

    echo "--- backup files ---"
    ls -l "$BACKUP" 2>&1
    echo "--- checksums ---"
    if command -v md5sum >/dev/null 2>&1; then
        md5sum "$BACKUP"/*.bin "$BACKUP"/kernel-config.gz 2>/dev/null || true
    fi
    sync
    echo "done. copy $BACKUP to PC over USB."
} > "$LOG" 2>&1

sh "$DIR/showfile.sh" "$LOG" 60
