# The test kernel's assembly: the M-mode start-up and its small trap handler,
# the S-mode trap entry, and the switch to and from U-mode. See kernel.c.

#define MSTATUS_MPP_S   0x800
#define MSTATUS_MPP     0x1800
#define SSTATUS_SPP     0x100
#define FRAME           256

.option norvc

# --- M-mode -------------------------------------------------------------------

.section .text.start
.globl _start
_start:
    la      sp, machine_stack_top
    la      t0, machine_trap
    csrw    mtvec, t0
    csrw    mscratch, sp

    # PMP. Entry 0 takes one page away from S and U mode; entry 1 opens the
    # rest of the address space to them.
    la      t0, forbidden_page
    srli    t0, t0, 2
    ori     t0, t0, 0x1ff           # NAPOT, 4 KiB
    csrw    pmpaddr0, t0
    li      t0, -1
    csrw    pmpaddr1, t0
    li      t0, 0x1f18              # entry 1: NAPOT, RWX; entry 0: NAPOT, nothing
    csrw    pmpcfg0, t0

    # Delegate to S-mode what a kernel handles itself: every exception but
    # the environment call from S-mode, and the supervisor interrupts.
    li      t0, 0xb1ff
    csrw    medeleg, t0
    li      t0, 0x222
    csrw    mideleg, t0

    # Let S-mode read the time and own its timer (Sstc).
    li      t0, 7
    csrw    mcounteren, t0
    li      t0, 1
    slli    t0, t0, 63
    csrw    menvcfg, t0

    # Enter the kernel in S-mode.
    li      t0, MSTATUS_MPP
    csrc    mstatus, t0
    li      t0, MSTATUS_MPP_S
    csrs    mstatus, t0
    la      t0, kernel_main
    csrw    mepc, t0
    la      sp, kernel_stack_top
    mret

# The only trap M-mode expects is the kernel's environment call, which is a
# function call: a7 selects the service, a0 is its argument and result.
#   0  power off with the exit code in a0
#   1  return a0 + 1
# Anything else powers off with code 99.
.align 2
machine_trap:
    csrr    t0, mcause
    li      t1, 9                   # environment call from S-mode
    bne     t0, t1, 2f
    beqz    a7, 1f
    li      t1, 1
    bne     a7, t1, 2f
    addi    a0, a0, 1
    csrr    t0, mepc
    addi    t0, t0, 4
    csrw    mepc, t0
    mret
2:  li      a0, 99
1:  slli    a0, a0, 16
    li      t0, 0x3333
    or      a0, a0, t0
    li      t0, 0x100000
    sw      a0, 0(t0)
3:  j       3b

# --- S-mode trap entry ----------------------------------------------------------

# sscratch is zero while the kernel runs and holds the kernel stack pointer
# while user code runs. The handler in C gets the cause, the address and value
# of the trap and the saved registers, and returns the address to resume at.
.text
.globl supervisor_trap
.align 2
supervisor_trap:
    csrrw   sp, sscratch, sp
    bnez    sp, 1f
    csrrw   sp, sscratch, sp        # from the kernel: take sp back
    addi    sp, sp, -FRAME
    sd      x0, 8(sp)               # no user stack pointer
    j       2f
1:  addi    sp, sp, -FRAME          # from user code
    sd      t0, 40(sp)
    csrrw   t0, sscratch, x0        # the user's sp; the kernel runs with sscratch 0
    sd      t0, 8(sp)
    ld      t0, 40(sp)
2:  sd      x1, 0(sp)
    sd      x3, 16(sp)
    sd      x4, 24(sp)
    sd      x5, 40(sp)
    sd      x6, 48(sp)
    sd      x7, 56(sp)
    sd      x8, 64(sp)
    sd      x9, 72(sp)
    sd      x10, 80(sp)
    sd      x11, 88(sp)
    sd      x12, 96(sp)
    sd      x13, 104(sp)
    sd      x14, 112(sp)
    sd      x15, 120(sp)
    sd      x16, 128(sp)
    sd      x17, 136(sp)
    sd      x18, 144(sp)
    sd      x19, 152(sp)
    sd      x20, 160(sp)
    sd      x21, 168(sp)
    sd      x22, 176(sp)
    sd      x23, 184(sp)
    sd      x24, 192(sp)
    sd      x25, 200(sp)
    sd      x26, 208(sp)
    sd      x27, 216(sp)
    sd      x28, 224(sp)
    sd      x29, 232(sp)
    sd      x30, 240(sp)
    sd      x31, 248(sp)

    csrr    a0, scause
    csrr    a1, sepc
    csrr    a2, stval
    mv      a3, sp
    call    handle_trap
    csrw    sepc, a0

    ld      x1, 0(sp)
    ld      x3, 16(sp)
    ld      x4, 24(sp)
    ld      x6, 48(sp)
    ld      x7, 56(sp)
    ld      x8, 64(sp)
    ld      x9, 72(sp)
    ld      x10, 80(sp)
    ld      x11, 88(sp)
    ld      x12, 96(sp)
    ld      x13, 104(sp)
    ld      x14, 112(sp)
    ld      x15, 120(sp)
    ld      x16, 128(sp)
    ld      x17, 136(sp)
    ld      x18, 144(sp)
    ld      x19, 152(sp)
    ld      x20, 160(sp)
    ld      x21, 168(sp)
    ld      x22, 176(sp)
    ld      x23, 184(sp)
    ld      x24, 192(sp)
    ld      x25, 200(sp)
    ld      x26, 208(sp)
    ld      x27, 216(sp)
    ld      x28, 224(sp)
    ld      x29, 232(sp)
    ld      x30, 240(sp)
    ld      x31, 248(sp)
    ld      t0, 8(sp)               # the user's sp, or zero
    beqz    t0, 3f
    addi    t0, sp, FRAME           # back to user code: sscratch holds the kernel sp
    csrw    sscratch, t0
    ld      t0, 40(sp)
    ld      sp, 8(sp)
    sret
3:  ld      t0, 40(sp)
    addi    sp, sp, FRAME
    sret

# --- U-mode -------------------------------------------------------------------

# long run_user(unsigned long entry, unsigned long stack, unsigned long argument)
# Runs user code until it asks to exit, and returns the value it exits with.
.globl run_user
run_user:
    addi    sp, sp, -112
    sd      ra, 0(sp)
    sd      s0, 8(sp)
    sd      s1, 16(sp)
    sd      s2, 24(sp)
    sd      s3, 32(sp)
    sd      s4, 40(sp)
    sd      s5, 48(sp)
    sd      s6, 56(sp)
    sd      s7, 64(sp)
    sd      s8, 72(sp)
    sd      s9, 80(sp)
    sd      s10, 88(sp)
    sd      s11, 96(sp)
    la      t0, kernel_context
    sd      sp, 0(t0)
    csrw    sscratch, sp
    csrw    sepc, a0
    li      t0, SSTATUS_SPP
    csrc    sstatus, t0
    mv      sp, a1
    mv      a0, a2
    sret

# void leave_user(long value)
# Called by the trap handler when user code asks to exit: abandons the trap
# and returns from run_user.
.globl leave_user
leave_user:
    la      t0, kernel_context
    ld      sp, 0(t0)
    csrw    sscratch, x0
    li      t0, SSTATUS_SPP         # as if the trap had come from the kernel
    csrs    sstatus, t0
    ld      ra, 0(sp)
    ld      s0, 8(sp)
    ld      s1, 16(sp)
    ld      s2, 24(sp)
    ld      s3, 32(sp)
    ld      s4, 40(sp)
    ld      s5, 48(sp)
    ld      s6, 56(sp)
    ld      s7, 64(sp)
    ld      s8, 72(sp)
    ld      s9, 80(sp)
    ld      s10, 88(sp)
    ld      s11, 96(sp)
    addi    sp, sp, 112
    ret

# Accesses the kernel expects may fault. Each is one four-byte instruction, so
# that the trap handler can step over it.
.globl probe_read
probe_read:
    ld      a0, 0(a0)
    ret
.globl probe_write
probe_write:
    sd      a1, 0(a0)
    ret
.globl probe_execute
probe_execute:
    jr      a0

.bss
.align 3
kernel_context:
    .quad   0

# --- The user program -----------------------------------------------------------

# Position-independent, since it runs at another address than it is linked
# at. a0 is the address of its data page. Environment calls: a7 = 1 reports
# progress with a value in a0; a7 = 2 exits with the value in a0.
.section .user, "ax"
.globl user_program
.align 12
user_program:
    mv      s0, a0
    li      t0, 0x1234
    sd      t0, 0(s0)               # its own page is writable
    ld      a0, 0(s0)
    li      a7, 1
    ecall                           # report what it read back

    li      t0, 1
    slli    t0, t0, 31              # 0x8000_0000: kernel memory
    ld      t1, 0(t0)               # a page fault; the kernel steps over it
    sret                            # illegal in U-mode
    csrr    t1, sstatus             # so is this
    wfi                             # and this

    li      a0, 0x5678
    li      a7, 1
    ecall                           # still alive

    li      a0, 42
    li      a7, 2
    ecall                           # exit
1:  j       1b
