/*
 * Starts Linux as the phone's bootloader does: with the device tree in x0. It
 * is needed because QEMU would put the kernel where the phone's firmware is.
 */
    .global _start
_start:
    ldr     x0, =0xb8000000
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    ldr     x4, =0xa8000000
    br      x4
