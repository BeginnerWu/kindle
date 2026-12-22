#!/bin/sh
# Enable optional boot-to-reader (P4).
#
# Installs a small upstart job that starts lightreader.sh on framework_ready.
# The job is one-shot per boot: after the reader exits (e.g. "return to
# Kindle" from the quick panel), a /tmp marker keeps it from immediately
# fighting the restarted Kindle UI. The next boot clears /tmp and starts the
# reader again. Reversible with disable-autostart.sh; KUAL/SSH are untouched.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
SYSROOT=${LR_SYSROOT:-}
MARKER="/tmp/lightreader-autostart-done"
JOB_NAME="lightreader.conf"
BACKUP="$DATA/autostart-backup"
LAUNCHER="$DIR/lightreader.sh"

if [ -z "$SYSROOT" ] && [ "$(id -u)" != "0" ]; then
    echo "enable-autostart: 请通过 KUAL 以 root 运行" >&2
    exit 1
fi
if [ ! -f "$LAUNCHER" ]; then
    echo "enable-autostart: 找不到 $LAUNCHER" >&2
    exit 1
fi
if [ -d "$SYSROOT/etc/upstart" ]; then
    INIT_DIR="$SYSROOT/etc/upstart"
elif [ -d "$SYSROOT/etc/init" ]; then
    INIT_DIR="$SYSROOT/etc/init"
else
    echo "enable-autostart: 找不到 upstart 配置目录" >&2
    exit 1
fi
JOB="$INIT_DIR/$JOB_NAME"

mkdir -p "$DATA" "$BACKUP" || exit 1

# Preserve a pre-existing foreign job so disable-autostart.sh can restore it.
if [ -f "$JOB" ]; then
    if ! grep -q "lightreader-autostart" "$JOB" 2>/dev/null; then
        cp -f "$JOB" "$BACKUP/$JOB_NAME" || exit 1
        printf '%s\n' "restore" > "$BACKUP/mode" || exit 1
    fi
else
    rm -f "$BACKUP/$JOB_NAME" "$BACKUP/mode"
fi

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
        echo "enable-autostart: 无法将根分区重新挂载为可写" >&2
        exit 1
    fi
    mounted=1
fi

chattr -i "$JOB" 2>/dev/null || true
cat > "$JOB" <<EOF
# lightreader-autostart (managed by enable-autostart.sh; disable-autostart.sh removes/restores it)
description "lightreader boot launcher"
start on framework_ready
task
script
    if [ -e "$MARKER" ]; then
        exit 0
    fi
    n=0
    while [ ! -f "$LAUNCHER" ] && [ "\$n" -lt 30 ]; do
        sleep 1
        n=\$((n + 1))
    done
    if [ ! -f "$LAUNCHER" ]; then
        exit 0
    fi
    LR_AUTOSTART=1 /bin/sh "$LAUNCHER"
    : > "$MARKER" 2>/dev/null || true
end script
EOF
if [ $? -ne 0 ]; then
    echo "enable-autostart: 写入 $JOB 失败" >&2
    exit 1
fi
chmod 0644 "$JOB" || exit 1
sync
echo "已启用开机直达：下次开机进入轻阅读（已备份到 $BACKUP）"
exit 0
