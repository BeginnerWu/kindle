#!/bin/sh
# kernel_install.sh — install the rebuilt IPv6 kernel and matching modules.
# Requires /mnt/us/lightreader/ipv6-kernel/CONFIRM to exist as a safety latch.
# Backs up the stock modules first, replaces modules, writes uImage at the
# stock main-kernel offset (0x41000) and verifies the write.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
PKG="$DATA/ipv6-kernel"
MODROOT="/lib/modules/3.0.35-lab126"
BACKUP="$DATA/backup"
MODBACKUP="$BACKUP/modules-stock-3.0.35-lab126"
LOG="$DATA/logs/kernel_install.txt"
EXPECT_MD5="d8b660293125525d58bc2bd513c708bc"

mkdir -p "$DATA/logs"
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

run() {
    echo "=== $(date) ==="
    echo "kernel install package: $PKG"
    if [ "$(id -u)" != "0" ]; then
        echo "ERROR: root is required; nothing changed"
        return 1
    fi
    if [ ! -f "$PKG/CONFIRM" ]; then
        echo "ERROR: safety latch $PKG/CONFIRM is missing; nothing changed"
        return 1
    fi
    if [ ! -f "$PKG/uImage" ] || [ ! -d "$PKG/modules" ]; then
        echo "ERROR: package missing uImage or modules/"
        return 1
    fi
    if [ ! -d "$MODROOT" ]; then
        echo "ERROR: $MODROOT not found"
        return 1
    fi

    actual=$(md5sum "$PKG/uImage")
    actual=${actual%% *}
    if [ "$actual" != "$EXPECT_MD5" ]; then
        echo "ERROR: uImage md5 mismatch: got $actual expected $EXPECT_MD5"
        echo "nothing changed"
        return 1
    fi
    echo "uImage checksum ok: $actual"
    echo "installing modules built for the new kernel (IPv6 ABI)"
    if [ ! -d "$MODBACKUP" ]; then
        echo "backing up stock modules to $MODBACKUP"
        mkdir -p "$MODBACKUP" || return 1
        cp -a "$MODROOT/." "$MODBACKUP/" || {
            echo "ERROR: could not back up stock modules; nothing changed"
            return 1
        }
    else
        echo "stock module backup already exists: $MODBACKUP"
    fi

    if ! mount -o remount,rw /; then
        echo "ERROR: cannot remount root filesystem read-write; nothing changed"
        return 1
    fi

    restore_modules() {
        echo "ERROR: $1; restoring stock modules"
        cp -a "$MODBACKUP/." "$MODROOT/" 2>&1 || \
            echo "WARNING: restoring stock modules failed"
        sync
        mount -o remount,ro / 2>/dev/null || true
    }

    count=0
    for ko in $(find "$PKG/modules" -type f -name '*.ko'); do
        base=${ko##*/}
        dst=$(find "$MODROOT" -type f -name "$base" 2>/dev/null | head -n 1)
        if [ -n "$dst" ]; then
            if ! cp "$ko" "$dst" || ! cmp -s "$ko" "$dst"; then
                restore_modules "replace $base failed"
                return 1
            fi
            echo "replaced $dst"
        else
            rel=${ko#"$PKG/modules/"}
            dst="$MODROOT/kernel/$rel"
            if ! mkdir -p "${dst%/*}" || ! cp "$ko" "$dst" || \
               ! cmp -s "$ko" "$dst"; then
                restore_modules "add $base failed"
                return 1
            fi
            echo "added $dst"
        fi
        count=$((count + 1))
    done
    echo "modules processed: $count"
    if command -v depmod >/dev/null 2>&1; then
        depmod -a 3.0.35-lab126 2>&1 || echo "warning: depmod failed (ignored)"
    fi
    sync

    size=$(wc -c < "$PKG/uImage")
    echo "flashing uImage to /dev/mmcblk0 at byte offset 0x41000 (size=$size)"
    if ! dd if="$PKG/uImage" of=/dev/mmcblk0 bs=4096 seek=65 \
            conv=notrunc 2>/dev/null; then
        restore_modules "dd kernel write failed"
        return 1
    fi
    sync

    fullblocks=$((size / 4096))
    want=$(dd if="$PKG/uImage" bs=4096 count=$fullblocks 2>/dev/null \
        | md5sum)
    want=${want%% *}
    got=$(dd if=/dev/mmcblk0 bs=4096 skip=65 count=$fullblocks 2>/dev/null \
        | md5sum)
    got=${got%% *}
    if [ "$want" != "$got" ]; then
        restore_modules "kernel readback md5 mismatch (want $want got $got)"
        return 1
    fi
    echo "kernel readback verified ($fullblocks blocks, $size bytes)"

    sync
    mount -o remount,ro / 2>/dev/null || true
    sync
    echo "SUCCESS: IPv6 kernel and matching modules installed."
    echo "Stock modules backup: $MODBACKUP"
    echo "Reboot Kindle to start the new kernel."
    return 0
}

run > "$LOG" 2>&1
rc=$?
sh "$DIR/showfile.sh" "$LOG" 80
exit "$rc"
