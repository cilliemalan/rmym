/* The test kernel runs from the start of RAM, where mym starts a machine
 * that was given no other entry point. */
OUTPUT_ARCH(riscv)
ENTRY(_start)

SECTIONS
{
    . = 0x80000000;
    .text : { *(.text.start) *(.text .text.*) }
    /* The user program has a page of its own, mapped at another address. */
    . = ALIGN(4096);
    .user : { *(.user) }
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }
    .data : { *(.data .data.* .sdata .sdata.*) }
    . = ALIGN(4096);
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
    . = ALIGN(4096);
    . += 0x4000;
    kernel_stack_top = .;
    . += 0x1000;
    machine_stack_top = .;
}
