/* The ROM's data and stack sit in the TCM, above the memory SBL1 uses */
ENTRY(_start)
SECTIONS
{
    . = 0x00100000;
    .text : { *(.text.start) *(.text*) *(.rodata*) }
    ASSERT(SIZEOF(.data) == 0, "ROM code cannot have initialised data")
    .data : { *(.data*) }
    . = 0x08070000;
    bss_start = .;
    .bss (NOLOAD) : { *(.bss*) *(COMMON) }
    . = ALIGN(4);
    bss_end = .;
    ASSERT(. < 0x08074000, "too much data")
    stack_top = 0x08078000;
    /DISCARD/ : { *(.ARM*) *(.comment) *(.note*) }
}
