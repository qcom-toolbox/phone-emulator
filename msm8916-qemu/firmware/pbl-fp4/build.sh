#!/bin/bash
# Usage: ./build.sh <output.elf>
set -euo pipefail
cd "$(dirname "$0")"
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -ffreestanding -nostdlib -static \
    -march=armv8-a -mgeneral-regs-only -mstrict-align -fno-stack-protector \
    -fno-pic -no-pie -fno-tree-loop-distribute-patterns \
    -Wl,--build-id=none,--no-warn-rwx-segments,-z,max-page-size=4096 \
    -T pbl.ld start.S pbl.c ufs.c sha384.c -o "$1"
