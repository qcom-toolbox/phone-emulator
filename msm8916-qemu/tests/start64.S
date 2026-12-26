/* Bare-metal test entry. Loaded with -kernel (EL2) or -device loader (EL3). */
    .section .text.start, "ax"
    .global _start
_start:
    adr     x1, stack_top
    mrs     x0, mpidr_el1
    and     x0, x0, #3
    sub     x1, x1, x0, lsl #13     /* 8 KiB of stack per core */
    mov     sp, x1
    adr     x2, vectors
    mrs     x3, CurrentEL
    lsr     x3, x3, #2
    cmp     x3, #3
    b.eq    1f
    msr     vbar_el2, x2
    mov     x4, #(7 << 3)           /* route IRQ/FIQ/SError to EL2 */
    msr     hcr_el2, x4
    b       2f
1:  msr     vbar_el3, x2
    mov     x4, #0x501              /* NS=1, RW=1, HCE=1, IRQ=0 */
    orr     x4, x4, #(3 << 1)       /* route IRQ/FIQ to EL3 */
    msr     scr_el3, x4
2:  isb
    cbnz    x0, 3f
    adr     x5, __bss_start
    adr     x6, __bss_end
4:  cmp     x5, x6
    b.hs    5f
    str     xzr, [x5], #8
    b       4b
5:  mov     x0, x3
    bl      main
    b       .
3:  bl      secondary_main
6:  wfe
    b       6b

    .global secondary_entry
secondary_entry:
    b       _start

    .macro vec target
    .balign 0x80
    b       \target
    .endm
    .balign 0x800
vectors:
    .rept 4
    vec     sync_entry
    vec     irq_entry
    vec     irq_entry
    vec     sync_entry
    .endr

irq_entry:
    sub     sp, sp, #192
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
    add     sp, sp, #192
    eret
sync_entry:
    bl      sync_handler
    b       .

    .bss
    .balign 16
    .space  4 * 8192
stack_top:
