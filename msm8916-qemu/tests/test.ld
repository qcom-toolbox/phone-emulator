ENTRY(_start)
SECTIONS
{
    . = 0x80080000;
    .text : { *(.text.start) *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss : ALIGN(16) { __bss_start = .; *(.bss*) . = ALIGN(16); __bss_end = .; }
}
