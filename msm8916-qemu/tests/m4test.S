/*
 * Entry of the test for code on a Mac's own processor: from EL2 to EL1
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
    .section .text.start, "ax"
    .global _start
_start:
    mov     x1, #(1 << 31)
    msr     hcr_el2, x1
    mov     x1, #0xf
    msr     s3_4_c12_c9_5, x1       /* ICC_SRE_EL2 */
    msr     cntvoff_el2, xzr
    mov     x1, #3
    msr     cnthctl_el2, x1
    adr     x1, 1f
    msr     elr_el2, x1
    mov     x1, #0x3c5
    msr     spsr_el2, x1
    isb
    eret
1:  mov     x1, #(3 << 20)
    msr     cpacr_el1, x1
    adr     x1, vectors
    msr     vbar_el1, x1
    adr     x1, stack_top
    mrs     x0, mpidr_el1
    ubfx    x0, x0, #8, #8
    sub     x1, x1, x0, lsl #13
    mov     sp, x1
    cbnz    x0, 3f
    adr     x5, __bss_start
    adr     x6, __bss_end
2:  str     xzr, [x5], #8
    cmp     x5, x6
    b.lo    2b
3:  isb
    bl      main
    b       .

    .balign 0x800
vectors:
    .rept 4
    .balign 0x80
    b       bad
    .balign 0x80
    b       irq
    .balign 0x80
    b       irq
    .balign 0x80
    b       bad
    .endr
irq:
    sub     sp, sp, #176
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x29, [sp, #144]
    str     x30, [sp, #160]
    bl      irq_handler
    ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x29, [sp, #144]
    ldr     x30, [sp, #160]
    add     sp, sp, #176
    eret
bad:
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    mrs     x2, far_el1
    bl      bad_handler
    b       .
    .bss
    .balign 16
    .space  8 * 8192
stack_top:
