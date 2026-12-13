# Kindle Paperwhite 2+ (armel / soft-float) cross toolchain.
#
# Toolchain: koreader/koxtoolchain "kindlepw2"
#   https://github.com/koreader/koxtoolchain/releases
#
# Expected layout after unpacking the release archive:
#   $HOME/x-tools/arm-kindlepw2-linux-gnueabi/bin/arm-kindlepw2-linux-gnueabi-gcc
#
# Usage:
#   cmake -S . -B build -G Ninja \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-kindlepw2.cmake \
#     -DCMAKE_BUILD_TYPE=Release

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)

set(TOOLCHAIN_PREFIX "arm-kindlepw2-linux-gnueabi" CACHE STRING "Cross compiler prefix")

set(CMAKE_C_COMPILER   "${TOOLCHAIN_PREFIX}-gcc")
set(CMAKE_CXX_COMPILER "${TOOLCHAIN_PREFIX}-g++")
set(CMAKE_AR           "${TOOLCHAIN_PREFIX}-ar")
set(CMAKE_RANLIB       "${TOOLCHAIN_PREFIX}-ranlib")
set(CMAKE_STRIP        "${TOOLCHAIN_PREFIX}-strip")

# KPW3 is Cortex-A9 with NEON, but the userspace is armel (soft-float ABI).
set(KINDLE_ARCH_FLAGS "-march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp")
set(CMAKE_C_FLAGS_INIT   "${KINDLE_ARCH_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "${KINDLE_ARCH_FLAGS}")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
