#!/bin/sh
# Disable optional boot-to-reader (P4): remove the managed upstart job, or
# restore the foreign job that enable-autostart.sh backed up.
# KUAL, SSH and /mnt/us data are left untouched.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
SYSROOT=${LR_SYSROOT:-}
MARKER="/tmp/lightreader-autostart-done"
JOB_NAME="lightreader.conf"
BACKUP="$DATA/autostart-backup"
LAUNCHER="$DIR/lightreader.sh"

if [ -z "$SYSROOT" ] && [ "$(id -u)" != "0" ]; then
    echo "disable-autostart: 请通过 KUAL 以 root 运行" >&2
    exit 1
fi
if [ -d "$SYSROOT/etc/upstart" ]; then
    INIT_DIR="$SYSROOT/etc/upstart"
elif [ -d "$SYSROOT/etc/init" ]; then
    INIT_DIR="$SYSROOT/etc/init"
else
    echo "disable-autostart: 找不到 upstart 配置目录" >&2
    exit 1
fi
JOB="$INIT_DIR/$JOB_NAME"

mounted=0
cleanup() {
    if [ "$mounted" = 1 ]; then
        mount -o ro,remount / 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

if [ -z "$SYSROOT" ]; then
    if ! mount -o rw,remount / 2>/dev/null; then
        echo "disable-autostart: 无法将根分区重新挂载为可写" >&2
        exit 1
    fi
    mounted=1
fi

chattr -i "$JOB" 2>/dev/null || true
if [ -f "$BACKUP/$JOB_NAME" ] && [ -f "$BACKUP/mode" ] &&
   grep -q '^restore$' "$BACKUP/mode" 2>/dev/null; then
    cp -f "$BACKUP/$JOB_NAME" "$JOB" || exit 1
    chmod 0644 "$JOB" || exit 1
    echo "已关闭开机直达：已恢复原来的 $JOB"
else
    rm -f "$JOB"
    echo "已关闭开机直达：已移除 $JOB"
fi
rm -f "$BACKUP/$JOB_NAME" "$BACKUP/mode" "$MARKER"
rmdir "$BACKUP" 2>/dev/null || true
sync
exit 0
