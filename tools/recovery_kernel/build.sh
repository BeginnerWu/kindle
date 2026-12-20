#!/usr/bin/env bash
# Build a temporary PW3 recovery kernel:
#  - exact running 3.0.35-lab126 config (IPv6 NOT enabled)
#  - stock recovery initramfs, with /init replaced by a small static helper
#    that restores /lib/modules from /mnt/us/lightreader/backup and sleeps.
#
# Usage: tools/recovery_kernel/build.sh [output-dir]

set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${RECOVERY_KERNEL_WORK:-"$ROOT/build-recovery-kernel"}
OUT=${1:-"$WORK/out"}
CROSS_COMPILE=${CROSS_COMPILE:-arm-kindlepw2-linux-gnueabi-}
KERNEL_REPO="paper42/kindle-linux-3.0.35-lab126"
KERNEL_COMMIT="72b2d4387d5732f2a323dd4e9c37779017a4695f"
CONFIG_SRC="$ROOT/tools/ipv6_kernel/wario-5.16.2.1.1.config"
INITRAMFS_STOCK="$ROOT/tools/ipv6_kernel/initramfs-stock.cpio.gz"
INIT_C="$ROOT/tools/recovery_kernel/init.c"
JOBS=${JOBS:-$(nproc)}

mkdir -p "$WORK" "$OUT"
WORK=$(cd "$WORK" && pwd)
OUT=$(cd "$OUT" && pwd)
SRC="$WORK/linux"

if [ ! -f "$SRC/Makefile" ]; then
    echo "== downloading kernel source $KERNEL_REPO@$KERNEL_COMMIT"
    curl -fL --retry 3 --retry-delay 2 -o "$WORK/kernel.tar.gz" \
        "https://codeload.github.com/$KERNEL_REPO/tar.gz/$KERNEL_COMMIT"
    rm -rf "$SRC"
    tar -xzf "$WORK/kernel.tar.gz" -C "$WORK"
    mv "$WORK/kindle-linux-3.0.35-lab126-$KERNEL_COMMIT" "$SRC"
fi

# Same modern toolchain compatibility fixes as the IPv6 kernel build.
for v in 12 13 14 15 16; do
    if [ ! -f "$SRC/include/linux/compiler-gcc$v.h" ]; then
        printf '#include <linux/compiler-gccN.h>\n' \
            > "$SRC/include/linux/compiler-gcc$v.h"
    fi
done

python3 - "$SRC" <<'PY'
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
system_c = root / "arch/arm/mach-mx6/system.c"
s = system_c.read_text(encoding="utf-8", errors="replace")
s2 = s.replace("void arch_idle_with_workaround(cpu)",
               "void arch_idle_with_workaround(int cpu)")
if s2 != s:
    system_c.write_text(s2, encoding="utf-8")

for p in list(root.rglob("*.S")) + list(root.rglob("*.s")):
    s = p.read_text(encoding="utf-8", errors="replace")
    o = s
    s = re.sub(r"(\.type\s+\S+\s*,\s*)#object\b", r"\1%object", s)
    s = re.sub(r"(\.type\s+\S+\s*,\s*)#function\b", r"\1%function", s)
    s = re.sub(r"(\.section\s+[^,\n]+,\s*)#alloc\s*,\s*#execinstr\b",
               r'\1"ax"', s)
    s = re.sub(r"(\.section\s+[^,\n]+,\s*)#alloc\b", r'\1"a"', s)
    if s != o:
        p.write_text(s, encoding="utf-8")

mxc_kconfig = root / "drivers/video/mxc/Kconfig"
ks = mxc_kconfig.read_text(encoding="utf-8", errors="replace")
if "config FB_MXC_EINK_REAGL\n" not in ks:
    ks = ks.replace(
        "config FB_MXC_EINK_WORK_BUFFER_B\n",
        'config FB_MXC_EINK_REAGL\n'
        '\ttristate "E-Ink REAGL support"\n'
        '\tdepends on FB_MXC_EINK_PANEL\n'
        '\n'
        'config FB_MXC_EINK_WORK_BUFFER_B\n',
        1,
    )
    mxc_kconfig.write_text(ks, encoding="utf-8")
PY

echo "== compiling static recovery init"
"${CROSS_COMPILE}gcc" -static -Os -s -Wall -Wextra \
    -o "$OUT/recovery-init" "$INIT_C"

echo "== creating recovery initramfs"
python3 - "$INITRAMFS_STOCK" "$OUT/recovery-init" "$OUT/initramfs-recovery.cpio" <<'PY'
import gzip
import sys
from pathlib import Path

stock_gz, init_bin, out_cpio = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
data = gzip.decompress(stock_gz.read_bytes())
init_data = init_bin.read_bytes()

entries = []
pos = 0
replaced = False
while pos + 110 <= len(data):
    hdr = data[pos:pos + 110]
    if hdr[:6] != b"070701":
        raise SystemExit("invalid cpio header at %d" % pos)
    fields = [int(hdr[6 + i * 8:6 + (i + 1) * 8], 16) for i in range(13)]
    namesize = fields[11]
    filesize = fields[6]
    name_b = data[pos + 110:pos + 110 + namesize]
    name = name_b[:-1].decode("utf-8", "replace") if name_b.endswith(b"\0") \
        else name_b.decode("utf-8", "replace")
    pos = (pos + 110 + namesize + 3) & ~3
    fdata = data[pos:pos + filesize]
    pos = (pos + filesize + 3) & ~3
    if name == "init":
        fields = list(fields)
        fields[1] = 0o100755
        fields[6] = len(init_data)
        fields[9] = 0
        fields[10] = 0
        fdata = init_data
        replaced = True
    entries.append((fields, name_b, fdata))
    if name == "TRAILER!!!":
        break

if not replaced:
    raise SystemExit("init entry not found in stock initramfs")

out = bytearray()
for fields, name_b, fdata in entries:
    fields = list(fields)
    fields[6] = len(fdata)
    hdr = b"070701" + b"".join(("%08X" % x).encode("ascii") for x in fields)
    out += hdr + name_b
    out += b"\0" * ((-(len(hdr) + len(name_b))) % 4)
    out += fdata
    out += b"\0" * ((-len(fdata)) % 4)
out_cpio.write_bytes(out)
print("recovery initramfs bytes:", len(out))
PY

# Stock running config, stock initramfs source.
cp "$CONFIG_SRC" "$SRC/.config"
python3 - "$SRC/.config" "$OUT/initramfs-recovery.cpio" <<'PY'
import sys

path = sys.argv[1]
initramfs = sys.argv[2]
lines = open(path, encoding="utf-8").read().splitlines()
out = []
for line in lines:
    if line.startswith("CONFIG_INITRAMFS_SOURCE="):
        continue
    if line.startswith("CONFIG_INITRAMFS_COMPRESSION_") or \
       line.startswith("# CONFIG_INITRAMFS_COMPRESSION_"):
        continue
    out.append(line)
out.append('CONFIG_INITRAMFS_SOURCE="%s"' % initramfs)
out.append("CONFIG_INITRAMFS_COMPRESSION_NONE=y")
open(path, "w", encoding="utf-8").write("\n".join(out) + "\n")
PY

echo "== oldconfig"
set +o pipefail
yes '' | make -C "$SRC" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" oldconfig \
    > "$OUT/oldconfig.log" 2>&1
rc=$?
set -o pipefail
if [ "$rc" -ne 0 ]; then
    tail -n 120 "$OUT/oldconfig.log"
    exit "$rc"
fi
if grep -q '^CONFIG_IPV6=y$' "$SRC/.config"; then
    echo "ERROR: recovery kernel unexpectedly enabled IPv6"
    exit 1
fi
if ! grep -q '^# CONFIG_IPV6 is not set$' "$SRC/.config"; then
    echo "ERROR: CONFIG_IPV6 is not disabled in recovery config"
    exit 1
fi
if ! grep -q '^CONFIG_INITRAMFS_SOURCE=' "$SRC/.config"; then
    echo "ERROR: initramfs source missing after oldconfig"
    exit 1
fi
cp "$SRC/.config" "$OUT/config-recovery"

KCFLAGS="-fcommon -Wno-error=implicit-int -Wno-error=implicit-function-declaration -Wno-error=incompatible-pointer-types -Wno-error=int-conversion"
echo "== building recovery uImage (jobs=$JOBS)"
make -C "$SRC" -j"$JOBS" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
    LOCALVERSION= KCFLAGS="$KCFLAGS" uImage \
    2>&1 | tee "$OUT/build.log"

if [ ! -f "$SRC/arch/arm/boot/uImage" ]; then
    echo "ERROR: uImage was not produced"
    exit 1
fi
cp "$SRC/arch/arm/boot/uImage" "$OUT/uImage"
cp "$SRC/arch/arm/boot/zImage" "$OUT/zImage"

python3 - "$SRC" "$OUT/uImage" "$OUT/build-info.txt" <<'PY'
import hashlib
import re
import struct
import sys
import zlib
from pathlib import Path

src = Path(sys.argv[1])
uimage_path = Path(sys.argv[2])
info_path = Path(sys.argv[3])

uts = (src / "include/generated/utsrelease.h").read_text(encoding="utf-8")
m = re.search(r'UTS_RELEASE "([^"]+)"', uts)
release = m.group(1) if m else "?"
b = uimage_path.read_bytes()
magic, hcrc, timestamp, size, load, entry, dcrc, os_, arch, typ, comp = \
    struct.unpack(">IIIIIIIBBBB", b[:32])
name = b[32:64].split(b"\0", 1)[0].decode("ascii", "replace")
if magic != 0x27051956 or load != 0x80008000 or entry != 0x80008000:
    print("ERROR: unexpected uImage header", hex(magic), hex(load), hex(entry))
    sys.exit(1)
payload = b[64:64 + size]
gz = payload.find(b"\x1f\x8b\x08")
if gz < 0:
    print("ERROR: compressed kernel not found")
    sys.exit(1)
vmlinux = zlib.decompressobj(16 + zlib.MAX_WBITS).decompress(payload[gz:])
if b"recovery: init started" not in vmlinux:
    print("ERROR: recovery init binary missing from kernel")
    sys.exit(1)
info = [
    "release=%s" % release,
    "uImage_name=%s" % name,
    "load=0x%08x" % load,
    "entry=0x%08x" % entry,
    "data_size=%d" % size,
    "file_size=%d" % len(b),
    "uImage_md5=%s" % hashlib.md5(b).hexdigest(),
    "uImage_sha256=%s" % hashlib.sha256(b).hexdigest(),
    "vmlinux_size=%d" % len(vmlinux),
    "recovery_init_embedded=yes",
    "ipv6=disabled",
]
info_path.write_text("\n".join(info) + "\n", encoding="utf-8")
print("\n".join(info))
PY

echo "== done: $OUT"
