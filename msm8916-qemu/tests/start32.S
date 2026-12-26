/* AArch32 secure entry, the state in which the boot ROM starts SBL1 */
    .arm
    .global _start
_start:
    ldr     r4, =0x078b0000
    mov     r0, #0x34
    str     r0, [r4, #0x04]
    mov     r0, #0x10
    str     r0, [r4, #0xa8]
    mov     r0, #0x20
    str     r0, [r4, #0xa8]
    mov     r0, #4
    str     r0, [r4, #0xa8]
    adr     r1, msg
    mov     r2, #(msg_end - msg)
    str     r2, [r4, #0x40]
1:  ldr     r0, [r1], #4
    str     r0, [r4, #0x100]
    subs    r2, r2, #4
    bgt     1b
    mrs     r0, cpsr
    and     r0, r0, #0x1f
    cmp     r0, #0x13               /* SVC mode */
    bne     3f
    mrc     p15, 0, r0, c1, c1, 0   /* SCR: readable only when secure */
    tst     r0, #1
    bne     3f
    adr     r1, ok
    mov     r2, #(ok_end - ok)
    str     r2, [r4, #0x40]
2:  ldr     r0, [r1], #4
    str     r0, [r4, #0x100]
    subs    r2, r2, #4
    bgt     2b
3:  wfi
    b       3b
    .balign 4
msg: .ascii "MSM8916 AArch32 reset test\r\n"
msg_end:
    .balign 4
ok: .ascii "PASS secure SVC mode\r\nRESULT: PASS\r\n"
ok_end:
    .balign 4
