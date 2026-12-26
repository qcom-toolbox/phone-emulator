ENTRY(_start)
SECTIONS
{
    /* The start of the RAM that TZ keeps for itself */
    . = 0x86500000;
    .text : { *(.text.start) *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    . = ALIGN(16);
    __bss_start = .;
    .bss : { *(.bss*) *(COMMON) }
    . = ALIGN(16);
    __bss_end = .;
    . += 0x4000;
    __stack_top = .;
}
