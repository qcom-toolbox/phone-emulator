/*
 * Boot ROM substitute of the Fairphone 4: reset entry, at EL3
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

    .section .text.start, "ax"
    .globl _start
_start:
    msr     daifset, #0xf
    adr     x0, vectors
    msr     vbar_el3, x0
    isb
    ldr     x0, =stack_top
    mov     sp, x0
    ldr     x0, =bss_start
    ldr     x1, =bss_end
1:  cmp     x0, x1
    b.hs    2f
    stp     xzr, xzr, [x0], #16
    b       1b
2:  bl      pbl_main
    /* x0: entry of the first program, its argument is in x1 */
    mov     x2, x0
    mov     x0, x1
    br      x2

    .globl hang
hang:
    wfi
    b       hang

    .ltorg

    .balign 2048
vectors:
    .rept 16
    b       hang
    .balign 128
    .endr
