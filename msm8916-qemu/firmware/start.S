/*
 * Entry and secure monitor vectors of the boot stub. See stub.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
        .section .text.start, "ax"
        .global _start
_start:
        ldr     x0, =__stack_top
        mov     sp, x0
        ldr     x0, =vectors
        msr     vbar_el3, x0
        ldr     x0, =__bss_start
        ldr     x1, =__bss_end
1:      cmp     x0, x1
        b.hs    2f
        str     xzr, [x0], #8
        b       1b
2:      bl      stub_setup

        /* Timers and coprocessors usable from the non-secure world */
        ldr     x0, =19200000
        msr     cntfrq_el0, x0
        msr     cptr_el3, xzr
        mov     x0, #0x33ff
        msr     cptr_el2, x0
        mov     x0, #3
        msr     cnthctl_el2, x0
        msr     cntvoff_el2, xzr
        msr     hcr_el2, xzr
        mrs     x0, midr_el1
        msr     vpidr_el2, x0
        mrs     x0, mpidr_el1
        msr     vmpidr_el2, x0
        ldr     x0, =0x00c50078
        msr     sctlr_el1, x0

        /* Non-secure, lower levels are AArch32, HVC enabled */
        mov     x0, #0x131
        msr     scr_el3, x0
        /* AArch32 supervisor mode, all interrupts masked */
        mov     x0, #0x1d3
        msr     spsr_el3, x0
        ldr     x0, =ABOOT_ENTRY
        msr     elr_el3, x0
        mov     x0, xzr
        mov     x1, xzr
        mov     x2, xzr
        isb
        eret

        .macro  hang
        .balign 0x80
        b       unexpected
        .endm

        .balign 0x800
vectors:
        .rept 8
        hang
        .endr
        .rept 4                         /* From AArch64 lower levels */
        hang
        .endr
        .balign 0x80                    /* Synchronous, from AArch32 */
        b       lower32_sync
        .rept 3
        hang
        .endr

unexpected:
        wfi
        b       unexpected

lower32_sync:
        sub     sp, sp, #256
        stp     x0, x1, [sp]
        stp     x2, x3, [sp, #16]
        stp     x4, x5, [sp, #32]
        stp     x6, x7, [sp, #48]
        stp     x8, x9, [sp, #64]
        stp     x10, x11, [sp, #80]
        stp     x12, x13, [sp, #96]
        stp     x14, x15, [sp, #112]
        stp     x16, x17, [sp, #128]
        stp     x18, x30, [sp, #144]
        mrs     x0, esr_el3
        lsr     x0, x0, #26
        cmp     x0, #0x13               /* SMC from AArch32 */
        b.ne    unexpected
        mov     x0, sp
        bl      stub_smc
        ldp     x0, x1, [sp]
        ldp     x2, x3, [sp, #16]
        ldp     x4, x5, [sp, #32]
        ldp     x6, x7, [sp, #48]
        ldp     x8, x9, [sp, #64]
        ldp     x10, x11, [sp, #80]
        ldp     x12, x13, [sp, #96]
        ldp     x14, x15, [sp, #112]
        ldp     x16, x17, [sp, #128]
        ldp     x18, x30, [sp, #144]
        add     sp, sp, #256
        eret
