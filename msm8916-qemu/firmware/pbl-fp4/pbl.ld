/*
 * XBL reserves these addresses for the ROM. The place of the ROM's data is not
 * known: this is the memory after what XBL and its security part use.
 */
ENTRY(_start)
SECTIONS
{
    . = 0x00300000;
    .text : { *(.text.start) *(.text*) *(.rodata*) }
    ASSERT(SIZEOF(.data) == 0, "ROM code cannot have initialised data")
    .data : { *(.data*) }
    ASSERT(. < 0x0033c000, "too much code")
    . = 0x14980000;
    bss_start = .;
    .bss (NOLOAD) : { *(.bss*) *(COMMON) }
    . = ALIGN(16);
    bss_end = .;
    . = ALIGN(4096) + 0x4000;
    stack_top = .;
    ASSERT(. < 0x149a0000, "too much data")
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
