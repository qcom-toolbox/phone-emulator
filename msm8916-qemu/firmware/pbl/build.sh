#!/bin/bash
# Usage: ./build.sh <output.elf>
set -euo pipefail
cd "$(dirname "$0")"
arm-none-eabi-gcc -Os -Wall -Wextra -ffreestanding -nostdlib -static \
    -march=armv7-a -marm -fno-stack-protector -fno-tree-loop-distribute-patterns \
    -Wl,--build-id=none,--no-warn-rwx-segments -T pbl.ld start.S pbl.c -lgcc -o "$1"
