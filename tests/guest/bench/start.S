# Start-up for a benchmark: a stack, floating point switched on, and then C.
# mym zeroes RAM, so .bss needs no clearing.

.section .text.start
.globl _start
_start:
    la      sp, stack_top
    li      t0, 0x2000              # mstatus.FS = initial
    csrs    mstatus, t0
    fscsr   x0
    call    benchmark_main
1:  j       1b
