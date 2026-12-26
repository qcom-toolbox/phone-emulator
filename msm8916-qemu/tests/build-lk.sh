#!/bin/bash
# Usage: ./build-lk.sh [source-dir]
# Fetches and builds Qualcomm's Little Kernel release for the DragonBoard
# 410c, without source changes. Needs gcc-arm-none-eabi.
set -euo pipefail
src=${1:-$HOME/msm8916-qemu/lk-caf}
url=https://git.codelinaro.org/clo/la/kernel/lk.git
ref=refs/heads/caf_migration/github-kernel_lk/linaro/release/LA.BR.1.2.7-03810-8x16.0
commit=86d35f50902134e53da520ed6e982556d32619a8

if [ ! -d "$src/.git" ]; then
    git init -q "$src"
    git -C "$src" fetch -q --depth 1 "$url" "$ref"
    git -C "$src" checkout -q FETCH_HEAD
fi
[ "$(git -C "$src" rev-parse HEAD)" = "$commit" ] ||
    { echo "unexpected LK commit in $src" >&2; exit 1; }
# The code predates GCC 10, which stopped merging duplicate globals
make -C "$src" -j "${JOBS:-8}" TOOLCHAIN_PREFIX=arm-none-eabi- \
    CC="arm-none-eabi-gcc -fcommon" EMMC_BOOT=1 msm8916 > "$src/build.log" 2>&1 ||
    { grep -E 'error:|Error ' "$src/build.log" >&2; exit 1; }
echo "$src/build-msm8916/lk.bin"
