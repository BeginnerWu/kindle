#!/usr/bin/env bash
# Build a LanguageBreak-jailbroken PW3 5.16.2.1.1 rootfs with the matching
# GCC 4.9 IPv6 modules.
#
# Usage:
#   tools/jailbreak_rootfs/build.sh <output-dir> <base-rootfs.img> \
#       <modules-dir> <languagebreak-extracted-dir> <hotfix-extracted-dir>
#
# The rootfs image is modified in place on a temporary loop mount:
#   - /etc/uks.sqsh          <- LanguageBreak/patchedUks.sqsh
#   - /etc/upstart/bridge.conf <- hotfix bridge.conf
#   - /usr/bin/logThis.sh    <- hotfix dispatch
#   - /PRE_GM_DEBUGGING_FEATURES_ENABLED__REMOVE_AT_GMC (empty)
#   - /MNTUS_EXEC (empty)
#   - 35 modules under /lib/modules/3.0.35-lab126/kernel
# p3 (/var/local) and p4 (/mnt/us) are not part of rootfs.img.  A small p4
# overlay zip is produced from the hotfix files as a fallback backup.

set -euo pipefail

if [ "$#" -ne 5 ]; then
    echo "usage: $0 <output-dir> <base-rootfs.img> <modules-dir> <languagebreak-extracted-dir> <hotfix-extracted-dir>" >&2
    exit 2
fi

OUT=$1
BASE=$2
MODULES=$3
LANGROOT=$4
HOTFIX=$5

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

for f in "$BASE" "$LANGROOT/LanguageBreak/patchedUks.sqsh" \
         "$HOTFIX/bridge.conf" "$HOTFIX/dispatch" "$HOTFIX/bridge" \
         "$HOTFIX/gandalf" "$HOTFIX/developer.keystore" \
         "$HOTFIX/updater_keys.sqsh" "$HOTFIX/json_simple-1.1.jar" \
         "$HOTFIX/fbink"; do
    if [ ! -f "$f" ]; then
        echo "ERROR: missing input file: $f" >&2
        exit 1
    fi
done
if [ ! -d "$MODULES" ]; then
    echo "ERROR: missing modules directory: $MODULES" >&2
    exit 1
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

check_sha256 "$EXPECTED_UKS_SHA256" "$LANGROOT/LanguageBreak/patchedUks.sqsh"
check_sha256 "$EXPECTED_BRIDGE_CONF_SHA256" "$HOTFIX/bridge.conf"
check_sha256 "$EXPECTED_DISPATCH_SHA256" "$HOTFIX/dispatch"
check_sha256 "$EXPECTED_BRIDGE_SHA256" "$HOTFIX/bridge"
check_sha256 "$EXPECTED_GANDALF_SHA256" "$HOTFIX/gandalf"

module_count=$(find "$MODULES" -type f -name '*.ko' | wc -l)
if [ "$module_count" != "$EXPECTED_MODULE_COUNT" ]; then
    echo "ERROR: expected $EXPECTED_MODULE_COUNT modules, found $module_count in $MODULES" >&2
    exit 1
fi

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
IMG="$OUT/rootfs-gcc49-ipv6-jailbreak.img"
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

echo "== applying LanguageBreak jailbreak files"
write_root_file "$LANGROOT/LanguageBreak/patchedUks.sqsh" \
    /etc/uks.sqsh 0644
write_root_file "$HOTFIX/bridge.conf" /etc/upstart/bridge.conf 0664
write_root_file "$HOTFIX/dispatch" /usr/bin/logThis.sh 0755
: > "$WORK_TMP/empty"
write_root_file "$WORK_TMP/empty" \
    /PRE_GM_DEBUGGING_FEATURES_ENABLED__REMOVE_AT_GMC 0644
write_root_file "$WORK_TMP/empty" /MNTUS_EXEC 0644

echo "== installing $module_count IPv6 modules"
installed=0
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

echo "== running depmod"
$SUDO depmod -b "$MNT" 3.0.35-lab126

$SUDO sync
$SUDO umount "$MNT"
$SUDO losetup -d "$LOOP"
LOOP=""

img_size=$(stat -c%s "$IMG")
if [ "$img_size" != "$EXPECTED_ROOTFS_SIZE" ]; then
    echo "ERROR: output rootfs size changed: $img_size (want $EXPECTED_ROOTFS_SIZE)" >&2
    exit 1
fi

echo "== creating optional p4 backup overlay"
python3 - "$HOTFIX" "$OUT/p4-jailbreak-overlay.zip" <<'PY'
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

img_md5=$(md5sum "$IMG" | awk '{print $1}')
img_sha256=$(sha256 "$IMG")
mod_manifest=$(cd "$MODULES" && find . -type f -name '*.ko' -print0 | \
    sort -z | xargs -0 sha256sum | sha256sum | awk '{print $1}')

cat > "$OUT/build-info.txt" <<EOF
rootfs_kind=languagebreak-ipv6
jailbreak=LanguageBreak-16.11.23
base_rootfs_md5=$base_md5
rootfs_size=$img_size
rootfs_md5=$img_md5
rootfs_sha256=$img_sha256
patched_uks_sha256=$EXPECTED_UKS_SHA256
bridge_conf_sha256=$EXPECTED_BRIDGE_CONF_SHA256
dispatch_sha256=$EXPECTED_DISPATCH_SHA256
module_count=$installed
modules_manifest_sha256=$mod_manifest
p4_overlay=p4-jailbreak-overlay.zip
EOF
cat "$OUT/build-info.txt"
echo "== done: $OUT"
