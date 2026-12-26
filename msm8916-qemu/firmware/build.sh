#!/bin/bash
# Usage: ./build.sh <output.elf>
# BOARD (dragonboard410c, wt88047), RAM_SIZE and ABOOT_ENTRY can be set in the environment.
set -euo pipefail
cd "$(dirname "$0")"
board=${BOARD:-dragonboard410c}
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -ffreestanding -nostdlib -static \
    -mgeneral-regs-only -mstrict-align -mno-outline-atomics \
    -fno-stack-protector -fno-pic -no-pie \
    -Wl,--build-id=none,--no-warn-rwx-segments -T stub.ld \
    -DBOARD_"${board^^}" -DRAM_SIZE="${RAM_SIZE:-0x40000000}" \
    -DABOOT_ENTRY="${ABOOT_ENTRY:-0x8f600000}" start.S stub.c -o "$1"
