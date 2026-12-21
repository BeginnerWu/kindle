#!/usr/bin/env bash
# Build a PW3 5.16.2.1.1 rootfs with matching GCC 4.9 IPv6/stock modules.
#
# Modes:
#   jailbreak        Apply the p1 files written by LanguageBreak + its hotfix
#                    (patched /etc/uks.sqsh, bridge.conf, logThis.sh, markers).
#   plain            Replace the kernel modules and run depmod.
#   plain-nodepmod   Replace the kernel modules, but leave modules.dep absent
#                    so the device's first-boot depmod -ae generates it.
#   depmod-only      Keep the stock modules untouched and only run depmod.
#
# Usage:
#   [BUILD_CONFIG=ipv6|stock] tools/jailbreak_rootfs/build.sh \
#       <jailbreak|plain|plain-nodepmod|depmod-only> <output-dir> \
#       <base-rootfs.img> <modules-dir> \
#       [<languagebreak-extracted-dir> <hotfix-extracted-dir>]
#
# Environment:
#   BUILD_CONFIG    ipv6 (default) or stock; names the output image
#   KERNEL_UIMAGE   optional matching uImage, hashed into build-info.txt
#
# The rootfs image is modified on a temporary loop mount.  p3 (/var/local)
# and p4 (/mnt/us) are not part of rootfs.img.  In jailbreak mode a small p4
# overlay zip is produced from the hotfix files as a fallback backup.

set -euo pipefail

if [ "$#" -lt 4 ]; then
    echo "usage: $0 <jailbreak|plain|plain-nodepmod|depmod-only> <output-dir> <base-rootfs.img> <modules-dir> [<languagebreak-extracted-dir> <hotfix-extracted-dir>]" >&2
    exit 2
fi

VARIANT=$1
OUT=$2
BASE=$3
MODULES=$4
BUILD_CONFIG=${BUILD_CONFIG:-ipv6}
KERNEL_UIMAGE=${KERNEL_UIMAGE:-}

case "$VARIANT" in
    jailbreak)
        if [ "$#" -ne 6 ]; then
            echo "ERROR: jailbreak mode needs <languagebreak-extracted-dir> <hotfix-extracted-dir>" >&2
            exit 2
        fi
        LANGROOT=$5
        HOTFIX=$6
        ;;
    plain|plain-nodepmod|depmod-only)
        if [ "$#" -ne 4 ]; then
            echo "ERROR: $VARIANT mode takes no LanguageBreak/hotfix directories" >&2
            exit 2
        fi
        LANGROOT=""
        HOTFIX=""
        ;;
    *)
        echo "ERROR: variant must be 'jailbreak', 'plain', 'plain-nodepmod' or 'depmod-only', got '$VARIANT'" >&2
        exit 2
        ;;
esac

case "$BUILD_CONFIG" in
    ipv6|stock) ;;
    *) echo "ERROR: BUILD_CONFIG must be 'ipv6' or 'stock', got '$BUILD_CONFIG'" >&2; exit 2 ;;
esac

EXPECTED_ROOTFS_SIZE=460800000
EXPECTED_ROOTFS_MD5=e0b55c15746ae451ebae28d55e741339
EXPECTED_UKS_SHA256=bb3ca3d24ae0eafde1b4766fe90e2ca4e530d0c8dcefd3c44073b5aa07e302e3
EXPECTED_BRIDGE_CONF_SHA256=e48566698c5fc7c19466ed9c3861861a53aadfce813bcb811ba73a45ba6096f1
EXPECTED_DISPATCH_SHA256=07e4d52aff6c9a954ec0a0e9fe79a814d4e21f049507c823e8000b623345ed46
EXPECTED_BRIDGE_SHA256=dbde52ef7efdec5d7eaa93a8a88cdae6d8be8595f100388ed7c02ccaee97304a
EXPECTED_GANDALF_SHA256=5ea53e29b772fe91224f02d565c040acf3c1096b5f428872edb93d7d8acd2417
EXPECTED_MODULE_COUNT=35
MODROOT=/lib/modules/3.0.35-lab126/kernel

sha256() {
    sha256sum "$1" | awk '{print $1}'
}

check_sha256() {
    local want=$1 file=$2 got
    got=$(sha256 "$file")
    if [ "$got" != "$want" ]; then
        echo "ERROR: sha256 mismatch for $file: got $got want $want" >&2
        exit 1
    fi
}

for f in "$BASE"; do
    if [ ! -f "$f" ]; then
        echo "ERROR: missing input file: $f" >&2
        exit 1
    fi
done
if [ "$VARIANT" != "depmod-only" ]; then
    if [ ! -d "$MODULES" ]; then
        echo "ERROR: missing modules directory: $MODULES" >&2
        exit 1
    fi
fi

if [ "$VARIANT" = "jailbreak" ]; then
    for f in "$LANGROOT/LanguageBreak/patchedUks.sqsh" \
             "$HOTFIX/bridge.conf" "$HOTFIX/dispatch" "$HOTFIX/bridge" \
             "$HOTFIX/gandalf" "$HOTFIX/developer.keystore" \
             "$HOTFIX/updater_keys.sqsh" "$HOTFIX/json_simple-1.1.jar" \
             "$HOTFIX/fbink"; do
        if [ ! -f "$f" ]; then
            echo "ERROR: missing LanguageBreak/hotfix file: $f" >&2
            exit 1
        fi
    done
fi

base_size=$(stat -c%s "$BASE")
if [ "$base_size" != "$EXPECTED_ROOTFS_SIZE" ]; then
    echo "ERROR: unexpected base rootfs size: $base_size (want $EXPECTED_ROOTFS_SIZE)" >&2
    exit 1
fi
base_md5=$(md5sum "$BASE" | awk '{print $1}')
if [ "$base_md5" != "$EXPECTED_ROOTFS_MD5" ]; then
    echo "ERROR: unexpected base rootfs md5: $base_md5 (want $EXPECTED_ROOTFS_MD5)" >&2
    exit 1
fi

if [ "$VARIANT" = "jailbreak" ]; then
    check_sha256 "$EXPECTED_UKS_SHA256" "$LANGROOT/LanguageBreak/patchedUks.sqsh"
    check_sha256 "$EXPECTED_BRIDGE_CONF_SHA256" "$HOTFIX/bridge.conf"
    check_sha256 "$EXPECTED_DISPATCH_SHA256" "$HOTFIX/dispatch"
    check_sha256 "$EXPECTED_BRIDGE_SHA256" "$HOTFIX/bridge"
    check_sha256 "$EXPECTED_GANDALF_SHA256" "$HOTFIX/gandalf"
fi

if [ "$VARIANT" != "depmod-only" ]; then
    module_count=$(find "$MODULES" -type f -name '*.ko' | wc -l)
    if [ "$module_count" != "$EXPECTED_MODULE_COUNT" ]; then
        echo "ERROR: expected $EXPECTED_MODULE_COUNT modules, found $module_count in $MODULES" >&2
        exit 1
    fi
fi

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
IMG="$OUT/rootfs-gcc49-$BUILD_CONFIG-$VARIANT.img"
cp "$BASE" "$IMG"

if [ "$(id -u)" -eq 0 ]; then
    SUDO=""
else
    SUDO="sudo"
fi

MNT=$(mktemp -d)
WORK_TMP=$(mktemp -d)
LOOP=""
cleanup() {
    set +e
    if [ -n "${MNT:-}" ]; then
        $SUDO umount "$MNT" 2>/dev/null || true
        rmdir "$MNT" 2>/dev/null || true
    fi
    if [ -n "${LOOP:-}" ]; then
        $SUDO losetup -d "$LOOP" 2>/dev/null || true
    fi
    rm -rf "${WORK_TMP:-}"
}
trap cleanup EXIT

LOOP=$($SUDO losetup --find --show "$IMG")
$SUDO mount "$LOOP" "$MNT"

write_root_file() {
    local src=$1 dst=$2 mode=$3 immutable=${4:-yes}
    local target="$MNT$dst"
    $SUDO mkdir -p "$(dirname "$target")"
    if [ -e "$target" ] || [ -L "$target" ]; then
        $SUDO chattr -i "$target" 2>/dev/null || true
        $SUDO rm -f "$target"
    fi
    $SUDO cp "$src" "$target"
    $SUDO chown 0:0 "$target"
    $SUDO chmod "$mode" "$target"
    if [ "$immutable" = "yes" ]; then
        $SUDO chattr +i "$target" 2>/dev/null || \
            echo "WARN: chattr +i failed for $dst (continuing)" >&2
    fi
}

if [ "$VARIANT" = "jailbreak" ]; then
    echo "== applying LanguageBreak jailbreak files"
    write_root_file "$LANGROOT/LanguageBreak/patchedUks.sqsh" \
        /etc/uks.sqsh 0644
    write_root_file "$HOTFIX/bridge.conf" /etc/upstart/bridge.conf 0664
    write_root_file "$HOTFIX/dispatch" /usr/bin/logThis.sh 0755
    : > "$WORK_TMP/empty"
    write_root_file "$WORK_TMP/empty" \
        /PRE_GM_DEBUGGING_FEATURES_ENABLED__REMOVE_AT_GMC 0644
    write_root_file "$WORK_TMP/empty" /MNTUS_EXEC 0644
else
    echo "== $VARIANT mode: no LanguageBreak files are added"
fi

installed=0
if [ "$VARIANT" = "depmod-only" ]; then
    echo "== depmod-only: keeping the 35 stock modules untouched"
else
    echo "== installing $module_count $BUILD_CONFIG modules"
    while IFS= read -r -d '' ko; do
        rel=${ko#"$MODULES"/}
        dst="$MNT$MODROOT/$rel"
        if [ ! -f "$dst" ]; then
            echo "ERROR: stock module path missing in rootfs: $MODROOT/$rel" >&2
            exit 1
        fi
        $SUDO chattr -i "$dst" 2>/dev/null || true
        $SUDO cp "$ko" "$dst"
        $SUDO chown 0:0 "$dst"
        $SUDO chmod 0644 "$dst"
        if ! cmp -s "$ko" "$dst"; then
            echo "ERROR: module copy verification failed: $rel" >&2
            exit 1
        fi
        installed=$((installed + 1))
    done < <(find "$MODULES" -type f -name '*.ko' -print0)
    if [ "$installed" != "$EXPECTED_MODULE_COUNT" ]; then
        echo "ERROR: installed $installed modules, expected $EXPECTED_MODULE_COUNT" >&2
        exit 1
    fi
fi

if [ "$VARIANT" = "jailbreak" ]; then
    # Confirm the boot-critical p1 files are the expected ones.
    check_sha256 "$EXPECTED_UKS_SHA256" "$MNT/etc/uks.sqsh"
    check_sha256 "$EXPECTED_BRIDGE_CONF_SHA256" "$MNT/etc/upstart/bridge.conf"
    check_sha256 "$EXPECTED_DISPATCH_SHA256" "$MNT/usr/bin/logThis.sh"
    for p in /PRE_GM_DEBUGGING_FEATURES_ENABLED__REMOVE_AT_GMC /MNTUS_EXEC; do
        if [ ! -f "$MNT$p" ]; then
            echo "ERROR: expected jailbreak marker missing: $p" >&2
            exit 1
        fi
    done
else
    # Non-jailbreak modes must leave the stock uks image and bridge job untouched.
    if [ "$(sha256 "$MNT/etc/uks.sqsh")" = "$EXPECTED_UKS_SHA256" ]; then
        echo "ERROR: non-jailbreak rootfs unexpectedly contains patched /etc/uks.sqsh" >&2
        exit 1
    fi
    if [ -e "$MNT/etc/upstart/bridge.conf" ]; then
        echo "ERROR: non-jailbreak rootfs unexpectedly contains bridge.conf" >&2
        exit 1
    fi
fi

if [ "$VARIANT" = "plain-nodepmod" ]; then
    echo "== skipping depmod: leaving modules.dep absent for device first-boot depmod -ae"
    for f in modules.dep modules.alias modules.symbols modules.softdep modules.devname; do
        if [ -e "$MNT/lib/modules/3.0.35-lab126/$f" ]; then
            echo "ERROR: $f unexpectedly present after module-only copy" >&2
            exit 1
        fi
    done
else
    echo "== running depmod"
    $SUDO depmod -b "$MNT" 3.0.35-lab126
fi

$SUDO sync
$SUDO umount "$MNT"
$SUDO losetup -d "$LOOP"
LOOP=""

img_size=$(stat -c%s "$IMG")
if [ "$img_size" != "$EXPECTED_ROOTFS_SIZE" ]; then
    echo "ERROR: output rootfs size changed: $img_size (want $EXPECTED_ROOTFS_SIZE)" >&2
    exit 1
fi

overlay_name=none
if [ "$VARIANT" = "jailbreak" ]; then
    echo "== creating optional p4 backup overlay"
    python3 - "$HOTFIX" "$OUT/p4-$BUILD_CONFIG-jailbreak-overlay.zip" <<'PY'
import sys
import zipfile
from pathlib import Path

hotfix = Path(sys.argv[1])
out = Path(sys.argv[2])
files = {
    "mkk/bridge.conf": hotfix / "bridge.conf",
    "mkk/bridge.sh": hotfix / "bridge",
    "mkk/gandalf": hotfix / "gandalf",
    "mkk/developer.keystore": hotfix / "developer.keystore",
    "mkk/updater_keys.sqsh": hotfix / "updater_keys.sqsh",
    "mkk/json_simple-1.1.jar": hotfix / "json_simple-1.1.jar",
    "mkk/dispatch.sh": hotfix / "dispatch",
    "libkh/bin/fbink": hotfix / "fbink",
}
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as zf:
    for name, src in files.items():
        zf.write(src, name)
print("overlay entries:", ", ".join(files))
PY
    overlay_name=$(basename "$OUT/p4-$BUILD_CONFIG-jailbreak-overlay.zip")
fi

img_md5=$(md5sum "$IMG" | awk '{print $1}')
img_sha256=$(sha256 "$IMG")
if [ "$VARIANT" = "depmod-only" ]; then
    mod_manifest=none
else
    mod_manifest=$(cd "$MODULES" && find . -type f -name '*.ko' -print0 | \
        sort -z | xargs -0 sha256sum | sha256sum | awk '{print $1}')
fi

case "$VARIANT" in
    jailbreak) rootfs_kind="languagebreak-$BUILD_CONFIG" ;;
    *) rootfs_kind="$BUILD_CONFIG-$VARIANT" ;;
esac

{
    echo "rootfs_kind=$rootfs_kind"
    echo "build_config=$BUILD_CONFIG"
    echo "variant=$VARIANT"
    echo "jailbreak=$([ "$VARIANT" = "jailbreak" ] && echo LanguageBreak-16.11.23 || echo none)"
    echo "base_rootfs_md5=$base_md5"
    echo "rootfs_size=$img_size"
    echo "rootfs_md5=$img_md5"
    echo "rootfs_sha256=$img_sha256"
    echo "module_count=$installed"
    echo "modules_manifest_sha256=$mod_manifest"
    echo "p4_overlay=$overlay_name"
    if [ "$VARIANT" = "jailbreak" ]; then
        echo "patched_uks_sha256=$EXPECTED_UKS_SHA256"
        echo "bridge_conf_sha256=$EXPECTED_BRIDGE_CONF_SHA256"
        echo "dispatch_sha256=$EXPECTED_DISPATCH_SHA256"
    fi
    if [ -n "$KERNEL_UIMAGE" ]; then
        if [ ! -f "$KERNEL_UIMAGE" ]; then
            echo "ERROR: KERNEL_UIMAGE not found: $KERNEL_UIMAGE" >&2
            exit 1
        fi
        echo "kernel_uImage_md5=$(md5sum "$KERNEL_UIMAGE" | awk '{print $1}')"
        echo "kernel_uImage_sha256=$(sha256 "$KERNEL_UIMAGE")"
    fi
} > "$OUT/build-info.txt"
cat "$OUT/build-info.txt"
echo "== done: $OUT"
