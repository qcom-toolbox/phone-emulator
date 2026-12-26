/*
 * Boot ROM substitute: reset entry
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

    .arch armv7-a
    .arm
    .section .text.start, "ax"
    .globl _start
_start:
    b       reset
    b       hang
    b       hang
    b       hang
    b       hang
    b       hang
    b       hang
    b       hang

reset:
    cpsid   aif, #0x13
    mrc     p15, 0, r0, c0, c0, 5
    ands    r0, r0, #3
    bne     secondary
    ldr     sp, =stack_top
    ldr     r0, =bss_start
    ldr     r1, =bss_end
    mov     r2, #0
1:  cmp     r0, r1
    strlo   r2, [r0], #4
    blo     1b
    bl      pbl_main
    /* r0: entry of the first loader, its argument is in r1 */
    mov     r2, r0
    mov     r0, r1
    bx      r2

hang:
    wfi
    b       hang

    /* TZ leaves the address where a woken core should go */
secondary:
    ldr     r1, =0
    b       hang

    .ltorg
