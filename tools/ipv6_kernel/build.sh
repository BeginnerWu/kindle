#!/usr/bin/env bash
# Build a PW3 3.0.35-lab126 kernel from the device's exact /proc/config.gz.
# BUILD_KIND=ipv6 (default) enables built-in IPv6; BUILD_KIND=stock keeps the
# config untouched (control build).  Outputs uImage, modules, and checks.
#
# Usage:
#   [BUILD_KIND=ipv6|stock] tools/ipv6_kernel/build.sh [output-dir]
#
# Environment:
#   BUILD_KIND         ipv6 (default) or stock
#   IPV6_KERNEL_WORK   working directory (default: build-ipv6-kernel)
#   CROSS_COMPILE      cross prefix (default: arm-kindlepw2-linux-gnueabi-)

set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${IPV6_KERNEL_WORK:-"$ROOT/build-ipv6-kernel"}
OUT=${1:-"$WORK/out"}
CROSS_COMPILE=${CROSS_COMPILE:-arm-kindlepw2-linux-gnueabi-}
KERNEL_REPO="paper42/kindle-linux-3.0.35-lab126"
KERNEL_COMMIT="72b2d4387d5732f2a323dd4e9c37779017a4695f"
CONFIG_SRC="$ROOT/tools/ipv6_kernel/wario-5.16.2.1.1.config"
INITRAMFS_STOCK="$ROOT/tools/ipv6_kernel/initramfs-stock.cpio.gz"
INITRAMFS_CPIO="$WORK/initramfs-ipv6.cpio"
JOBS=${JOBS:-$(nproc)}
BUILD_KIND=${BUILD_KIND:-ipv6}
case "$BUILD_KIND" in
    ipv6|stock) ;;
    *) echo "ERROR: BUILD_KIND must be 'ipv6' or 'stock', got '$BUILD_KIND'" >&2; exit 1 ;;
esac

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

# The Kindle cross toolchain is GCC 14; Linux 3.0 only ships compiler headers
# through GCC 9 (plus the repo's GCC 11 shim).  All recent GCCs use the same
# compiler-gccN.h definitions.
for v in 12 13 14 15 16; do
    if [ ! -f "$SRC/include/linux/compiler-gcc$v.h" ]; then
        printf '#include <linux/compiler-gccN.h>\n' \
            > "$SRC/include/linux/compiler-gcc$v.h"
    fi
done

# Small source compatibility fixes for modern toolchains (GCC 14 / binutils):
#  - Amazon's arch_idle_with_workaround() has an untyped K&R parameter.
#  - Old ARM asm used "#alloc/#execinstr/#object/#function" GAS syntax that
#    current binutils rejects.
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

# The stock config sets CONFIG_FB_MXC_EINK_REAGL=m but this GPL tree lacks
# its Kconfig entry; add it so oldconfig keeps the option and the module
# retains REAGL support.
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

# Materialize the stock initramfs archive before oldconfig; it will be
# rewritten with newly built modules after the module build step.
python3 - "$INITRAMFS_STOCK" "$INITRAMFS_CPIO" <<'PY'
import gzip
import sys
from pathlib import Path

Path(sys.argv[2]).write_bytes(gzip.decompress(Path(sys.argv[1]).read_bytes()))
PY

# Start from the exact running-kernel config.  ipv6 mode enables core IPv6;
# stock mode leaves the network stack as-is.  Both embed the stock recovery
# initramfs so the only differences are the compiler and CONFIG_IPV6.
cp "$CONFIG_SRC" "$SRC/.config"
python3 - "$SRC/.config" "$INITRAMFS_CPIO" "$BUILD_KIND" <<'PY'
import sys

path = sys.argv[1]
initramfs = sys.argv[2]
kind = sys.argv[3]
lines = open(path, encoding="utf-8").read().splitlines()
out = []
for line in lines:
    if kind == "ipv6":
        if line.strip() == "# CONFIG_IPV6 is not set":
            continue
        if line.startswith("CONFIG_IPV6=") or line.startswith("# CONFIG_IPV6_"):
            continue
    if line.startswith("CONFIG_INITRAMFS_SOURCE="):
        continue
    if line.startswith("CONFIG_INITRAMFS_COMPRESSION_") or \
       line.startswith("# CONFIG_INITRAMFS_COMPRESSION_"):
        continue
    out.append(line)
if kind == "ipv6":
    out.append("CONFIG_IPV6=y")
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
if [ "$BUILD_KIND" = "ipv6" ]; then
    if ! grep -q '^CONFIG_IPV6=y$' "$SRC/.config"; then
        echo "ERROR: CONFIG_IPV6=y not present after oldconfig"
        tail -n 80 "$OUT/oldconfig.log"
        exit 1
    fi
else
    if ! grep -q '^# CONFIG_IPV6 is not set$' "$SRC/.config"; then
        echo "ERROR: CONFIG_IPV6 is not disabled in stock build"
        tail -n 80 "$OUT/oldconfig.log"
        exit 1
    fi
fi
if ! grep -q '^CONFIG_FB_MXC_EINK_REAGL=m$' "$SRC/.config"; then
    echo "ERROR: CONFIG_FB_MXC_EINK_REAGL=m lost after oldconfig"
    tail -n 80 "$OUT/oldconfig.log"
    exit 1
fi
cp "$SRC/.config" "$OUT/config-$BUILD_KIND"

GCC_VERSION=$("${CROSS_COMPILE}gcc" --version 2>/dev/null | head -n 1)
GCC_MAJOR=$("${CROSS_COMPILE}gcc" -dumpversion 2>/dev/null | cut -d. -f1)
echo "== compiler: $GCC_VERSION (kind=$BUILD_KIND)"
if [ "${GCC_MAJOR:-0}" -ge 10 ] 2>/dev/null; then
    # -fcommon: Linux 3.0 predates GCC 10's -fno-common default.
    KCFLAGS="-fcommon -Wno-error=implicit-int -Wno-error=implicit-function-declaration -Wno-error=incompatible-pointer-types -Wno-error=int-conversion"
else
    # GCC 4.x (the vendor compiler era) needs none of the modern workarounds
    # and rejects some of the -Wno-error=* flags introduced later.
    KCFLAGS=""
fi

echo "== building modules (jobs=$JOBS)"
make -C "$SRC" -j"$JOBS" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
    LOCALVERSION= KCFLAGS="$KCFLAGS" modules \
    2>&1 | tee "$OUT/build-modules.log"

echo "== replacing modules in stock initramfs"
python3 - "$INITRAMFS_STOCK" "$SRC" "$INITRAMFS_CPIO" <<'PY'
import gzip
import sys
from pathlib import Path

stock_gz, src, out_cpio = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
data = gzip.decompress(stock_gz.read_bytes())

replace = {
    "lib/modules/3.0.35-lab126/kernel/drivers/usb/gadget/g_file_storage.ko":
        "drivers/usb/gadget/g_file_storage.ko",
    "lib/modules/3.0.35-lab126/kernel/drivers/usb/gadget/arcotg_udc.ko":
        "drivers/usb/gadget/arcotg_udc.ko",
    "lib/modules/3.0.35-lab126/kernel/drivers/usb/otg/fsl_otg_arc.ko":
        "drivers/usb/otg/fsl_otg_arc.ko",
    "lib/modules/3.0.35-lab126/kernel/drivers/usb/host/ehci-hcd.ko":
        "drivers/usb/host/ehci-hcd.ko",
    "lib/modules/3.0.35-lab126/kernel/drivers/video/mxc/mxc_epdc_fb.ko":
        "drivers/video/mxc/mxc_epdc_fb.ko",
}

entries = []
pos = 0
replaced = 0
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
    if name in replace:
        fdata = (src / replace[name]).read_bytes()
        replaced += 1
    entries.append((fields, name_b, fdata))
    if name == "TRAILER!!!":
        break

if replaced != len(replace):
    raise SystemExit("replaced %d of %d initramfs modules" %
                     (replaced, len(replace)))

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
print("initramfs modules replaced:", replaced,
      "archive bytes:", len(out))
PY

echo "== building uImage (jobs=$JOBS)"
make -C "$SRC" -j"$JOBS" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
    LOCALVERSION= KCFLAGS="$KCFLAGS" uImage \
    2>&1 | tee "$OUT/build.log"

if [ ! -f "$SRC/arch/arm/boot/uImage" ]; then
    echo "ERROR: uImage was not produced"
    exit 1
fi

cp "$SRC/arch/arm/boot/uImage" "$OUT/uImage"
cp "$SRC/arch/arm/boot/zImage" "$OUT/zImage"

# Verify version string and uImage header expected by the stock PW3 boot chain.
python3 - "$SRC" "$OUT/uImage" "$OUT/build-info.txt" "$BUILD_KIND" "$GCC_VERSION" <<'PY'
import hashlib
import re
import struct
import sys
from pathlib import Path

src = Path(sys.argv[1])
uimage_path = Path(sys.argv[2])
info_path = Path(sys.argv[3])
kind = sys.argv[4]
compiler = sys.argv[5]

uts = (src / "include/generated/utsrelease.h").read_text(encoding="utf-8")
m = re.search(r'UTS_RELEASE "([^"]+)"', uts)
release = m.group(1) if m else "?"
if release != "3.0.35-lab126":
    print("ERROR: unexpected UTS_RELEASE:", release)
    sys.exit(1)

b = uimage_path.read_bytes()
magic, hcrc, timestamp, size, load, entry, dcrc, os_, arch, typ, comp = \
    struct.unpack(">IIIIIIIBBBB", b[:32])
name = b[32:64].split(b"\0", 1)[0].decode("ascii", "replace")
if magic != 0x27051956:
    print("ERROR: bad uImage magic: %08x" % magic)
    sys.exit(1)
if name != "Linux-3.0.35-lab126":
    print("ERROR: unexpected uImage name:", repr(name))
    sys.exit(1)
if load != 0x80008000 or entry != 0x80008000:
    print("ERROR: unexpected load/entry: %08x/%08x" % (load, entry))
    sys.exit(1)

# Make sure the stock recovery initramfs is really embedded in the kernel.
import zlib
payload = b[64:64 + size]
gz = payload.find(b"\x1f\x8b\x08")
if gz < 0:
    print("ERROR: compressed kernel not found in uImage")
    sys.exit(1)
vmlinux = zlib.decompressobj(16 + zlib.MAX_WBITS).decompress(payload[gz:])
if b"bin/recovery-util" not in vmlinux or b"TRAILER!!!" not in vmlinux:
    print("ERROR: stock initramfs missing from built kernel")
    sys.exit(1)

config = (src / ".config").read_text(encoding="utf-8")
if "CONFIG_FB_MXC_EINK_REAGL=m\n" not in config:
    print("ERROR: CONFIG_FB_MXC_EINK_REAGL=m missing from final config")
    sys.exit(1)
if kind == "ipv6" and "CONFIG_IPV6=y\n" not in config:
    print("ERROR: CONFIG_IPV6=y missing from final config")
    sys.exit(1)
if kind == "stock" and "# CONFIG_IPV6 is not set\n" not in config:
    print("ERROR: CONFIG_IPV6 unexpectedly enabled in stock config")
    sys.exit(1)

info = [
    "build_kind=%s" % kind,
    "compiler=%s" % compiler,
    "release=%s" % release,
    "uImage_name=%s" % name,
    "load=0x%08x" % load,
    "entry=0x%08x" % entry,
    "data_size=%d" % size,
    "file_size=%d" % len(b),
    "uImage_sha256=%s" % hashlib.sha256(b).hexdigest(),
    "vmlinux_size=%d" % len(vmlinux),
    "initramfs_embedded=yes",
    "fb_eink_reagl=enabled",
]
info_path.write_text("\n".join(info) + "\n", encoding="utf-8")
print("\n".join(info))
PY

# Collect the external modules built with the same config (all =m entries).
rm -rf "$OUT/modules"
mkdir -p "$OUT/modules"
find "$SRC" -name '*.ko' -print0 | while IFS= read -r -d '' ko; do
    rel=${ko#"$SRC"/}
    mkdir -p "$OUT/modules/$(dirname "$rel")"
    cp "$ko" "$OUT/modules/$rel"
done
if ! grep -aq 'Doing REAGL Processing' \
        "$OUT/modules/drivers/video/mxc/mxc_epdc_fb.ko"; then
    echo "ERROR: rebuilt mxc_epdc_fb.ko lacks REAGL support"
    exit 1
fi
if command -v modinfo >/dev/null 2>&1; then
    modinfo "$OUT/modules/drivers/video/mxc/mxc_epdc_fb.ko" 2>/dev/null \
        | tee -a "$OUT/build-info.txt" || true
fi
echo "== done: $OUT"
