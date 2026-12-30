/* A benchmark runs from the start of RAM, in M-mode, on one stack. */
OUTPUT_ARCH(riscv)
ENTRY(_start)

SECTIONS
{
    . = 0x80000000;
    .text : { *(.text.start) *(.text .text.*) }
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }
    .data : { *(.data .data.* .sdata .sdata.*) }
    . = ALIGN(4096);
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
    . = ALIGN(4096);
    . += 0x10000;
    stack_top = .;
}
