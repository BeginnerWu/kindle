#!/usr/bin/env bash
# Build a PW3 3.0.35-lab126 control kernel with the GCC 4.9 cross toolchain
# from Ubuntu 16.04 (gcc-4.9-arm-linux-gnueabi 4.9.3, armel/soft-float).
# The stock kernel was built with GCC 4.9.1, so this is the closest
# readily-available compiler generation for A/B control builds.
#
# Runs inside an ubuntu:16.04 container; the caller bind-mounts the
# repository at /work and sets BUILD_KIND (stock or ipv6).

set -euo pipefail

export DEBIAN_FRONTEND=noninteractive

# Ubuntu 16.04 is EOL: pin the archive to the plain xenial pockets that still
# carry the GCC 4.9 cross packages.  trusted=yes skips the (long-expired)
# archive GPG key so apt does not reject the release with exit code 100.
cat > /etc/apt/sources.list <<'EOF'
deb [trusted=yes] http://archive.ubuntu.com/ubuntu xenial main universe
EOF
rm -f /etc/apt/sources.list.d/*.list /etc/apt/sources.list.d/*.sources

APT_OPTS="-o Acquire::Check-Valid-Until=false -o Acquire::AllowInsecureRepositories=true"
apt-get $APT_OPTS update
apt-get $APT_OPTS install -y --no-install-recommends \
    ca-certificates curl xz-utils build-essential \
    gcc-4.9-arm-linux-gnueabi binutils-arm-linux-gnueabi \
    libc6-dev-armel-cross \
    python3 bison flex bc libssl-dev kmod u-boot-tools

# gcc-4.9-arm-linux-gnueabi may only ship the versioned driver
# (arm-linux-gnueabi-gcc-4.9); Kbuild expects the unversioned name on PATH.
if ! command -v arm-linux-gnueabi-gcc >/dev/null 2>&1; then
    GCC49=$(command -v arm-linux-gnueabi-gcc-4.9)
    ln -sf "$GCC49" /usr/local/bin/arm-linux-gnueabi-gcc
fi
arm-linux-gnueabi-gcc --version | head -n 1
arm-linux-gnueabi-ld --version | head -n 1

cd /work
BUILD_KIND="${BUILD_KIND:-stock}" \
CROSS_COMPILE=arm-linux-gnueabi- \
    bash tools/ipv6_kernel/build.sh "build-gcc49-${BUILD_KIND}/out"
