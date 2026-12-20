#!/bin/sh
# ipv6_diag.sh — read-only Kindle IPv6 / kernel capability diagnostic.
# Writes a text report and shows it on screen. Does not modify the system.

set -u

DIR=$(cd "$(dirname "$0")" && pwd)
DATA=${LR_DATA:-/mnt/us/lightreader}
OUT="$DATA/logs/ipv6_diag.txt"

mkdir -p "$DATA/logs"
[ -x "$DIR/showfile.sh" ] || chmod 755 "$DIR/showfile.sh" 2>/dev/null || true

{
    echo "=== $(date) ==="
    echo "--- uname ---"
    uname -a 2>&1
    echo "--- /proc/version ---"
    cat /proc/version 2>&1
    echo "--- model ---"
    if [ -r /proc/device-tree/model ]; then
        tr -d '\0' < /proc/device-tree/model
        echo
    fi
    if [ -r /sys/firmware/devicetree/base/model ]; then
        tr -d '\0' < /sys/firmware/devicetree/base/model
        echo
    fi
    lipc-get-prop com.lab126.system model 2>/dev/null || true
    echo "--- /etc/version.txt ---"
    cat /etc/version.txt 2>/dev/null || true
    echo "--- /proc/cmdline ---"
    cat /proc/cmdline 2>/dev/null || true

    echo "--- IPv6 proc/sys presence ---"
    ls -ld /proc/sys/net/ipv6 /proc/net/if_inet6 2>&1

    echo "--- kernel config IPv6 ---"
    if [ -r /proc/config.gz ]; then
        (zcat /proc/config.gz 2>/dev/null || gzip -dc /proc/config.gz 2>/dev/null) \
            | grep -i 'IPV6' || echo "(no CONFIG_IPV6 entries)"
        echo "--- relevant kernel config ---"
        (zcat /proc/config.gz 2>/dev/null || gzip -dc /proc/config.gz 2>/dev/null) \
            | grep -E 'CONFIG_(MODULES|MODVERSIONS|MODULE_SIG|IKCONFIG|PACKET|TUN)=' || true
    else
        echo "/proc/config.gz missing or unreadable"
    fi

    KREL=$(uname -r 2>/dev/null)
    echo "--- /lib/modules/$KREL ---"
    echo "uname -r: $KREL"
    ls -la "/lib/modules/$KREL" 2>&1
    echo "--- ipv6 module files ---"
    find "/lib/modules/$KREL" -iname '*ipv6*' 2>/dev/null || true
    ls -la "/lib/modules/$KREL/kernel/net/ipv6" 2>&1
    echo "--- modules_disabled ---"
    cat /proc/sys/kernel/modules_disabled 2>&1
    echo "--- lsmod ---"
    lsmod 2>&1

    echo "--- /sys/class/net ---"
    ls -1 /sys/class/net 2>&1
    for d in /sys/class/net/*; do
        [ -e "$d" ] || continue
        echo "[$(basename "$d")]"
        echo -n "address="; cat "$d/address" 2>/dev/null
        echo -n "type="; cat "$d/type" 2>/dev/null
        echo -n "flags="; cat "$d/flags" 2>/dev/null
        echo -n "operstate="; cat "$d/operstate" 2>/dev/null
        echo -n "mtu="; cat "$d/mtu" 2>/dev/null
    done
    echo "--- /proc/net/dev ---"
    cat /proc/net/dev 2>&1
    echo "--- /proc/net/if_inet6 ---"
    cat /proc/net/if_inet6 2>&1
    echo "--- ifconfig / ip ---"
    ifconfig -a 2>&1 || true
    ip -6 addr 2>&1 || true
    ip -6 route 2>&1 || true

    echo "--- process identity ---"
    id 2>&1
    grep -E 'Cap(Eff|Prm|Bnd)' /proc/self/status 2>&1 || true
} > "$OUT" 2>&1

sh "$DIR/showfile.sh" "$OUT" 60
