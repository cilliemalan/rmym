# Landing pads (Zicfilp) in M-mode, for BEH-ISA-006. The upstream suite has no
# test of them. Written against the riscv-tests `p` environment and compared
# with Spike like the upstream tests.
#
# s0: where the trap handler resumes; s1: software-check exceptions taken;
# s2: how many more times the handler is to leave the expectation in force when
# it returns.

#include "riscv_test.h"
#include "test_macros.h"

#define CSR_MSECCFG_ 0x747
#define MSECCFG_MLPE_ (1 << 10)
#define MSTATUS_MPELP_ (1 << 41)
#define CAUSE_SOFTWARE_CHECK_ 18

# A landing pad is `auipc x0, label`. Written as a word so that any assembler
# will do. It must be four-byte aligned: put `.align 2` before its label.
#define LPAD(label) .word (((label) << 12) | 0x17)

# Checks that exactly `count` software-check exceptions have been taken.
#define EXPECT_TRAPS(count) li t3, count; bne s1, t3, fail

RVTEST_RV64M
RVTEST_CODE_BEGIN

  li s1, 0
  li s2, 0

  # 2: with landing pads off, a landing pad does nothing and none is needed.
  li TESTNUM, 2
  .align 2
  LPAD(0)
  LPAD(0x12345)
  la a0, 1f
  jr a0
  .align 2
1:nop
  EXPECT_TRAPS(0)

  # The enable bit is writable and was clear at reset.
  csrr t0, CSR_MSECCFG_
  bnez t0, fail
  li t0, MSECCFG_MLPE_
  csrs CSR_MSECCFG_, t0
  csrr t1, CSR_MSECCFG_
  bne t0, t1, fail

  # 3: an indirect jump to a landing pad.
  li TESTNUM, 3
  la a0, 1f
  jalr a0
  .align 2
1:LPAD(0)
  la a0, 1f
  jr a0
  .align 2
1:LPAD(0)
  EXPECT_TRAPS(0)

  # 4: an indirect jump to anything else.
  li TESTNUM, 4
  la a0, 1f
  la s0, 2f
  jr a0
  .align 2
1:j fail
2:EXPECT_TRAPS(1)

  # 5: a label must match x7.
  li TESTNUM, 5
  la a0, 1f
  li t2, 0x12345678
  jr a0
  .align 2
1:LPAD(0x12345)
  EXPECT_TRAPS(1)

  la a0, 1f
  la s0, 2f
  li t2, 0x54321678
  jr a0
  .align 2
1:LPAD(0x12345)
  j fail
2:EXPECT_TRAPS(2)

  # 6: returns (x1, x5) and software-guarded jumps (x7) need no landing pad.
  li TESTNUM, 6
  la ra, 1f
  ret
  .align 2
1:la t0, 1f
  jr t0
  .align 2
1:la t2, 1f
  jr t2
  .align 2
1:la t0, 1f
  jalr t1, t0
  .align 2
1:EXPECT_TRAPS(2)

  # 7: the compressed indirect jumps count too.
  li TESTNUM, 7
  la a0, 1f
  la s0, 2f
  c.jr a0
  .align 2
1:j fail
2:la a0, 1f
  la s0, 2f
  c.jalr a0
  .align 2
1:j fail
2:la a0, 1f
  c.jalr a0
  .align 2
1:LPAD(0)
  EXPECT_TRAPS(4)

  # 8: a landing pad must be four-byte aligned.
  li TESTNUM, 8
  la a0, 1f
  la s0, 2f
  jr a0
  .align 2
  c.nop
1:.word 0x17
  j fail
  .align 2
2:EXPECT_TRAPS(5)

  # 9: direct jumps and branches need no landing pad.
  li TESTNUM, 9
  jal 1f
1:beqz x0, 1f
1:EXPECT_TRAPS(5)

  # 10: the expectation survives a trap and return. The handler resumes at a
  # landing pad with the expectation still in force, which is accepted...
  li TESTNUM, 10
  li s2, 1
  la a0, 1f
  la s0, 2f
  jr a0
  .align 2
1:j fail
  .align 2
2:LPAD(0)
  EXPECT_TRAPS(6)

  # ...and at something else, which traps again.
  li s2, 1
  la a0, 1f
  la s0, 2f
  jr a0
  .align 2
1:j fail
2:nop               # not a landing pad: traps, and the handler comes back here
  EXPECT_TRAPS(8)

  # 11: with landing pads off again, nothing is expected.
  li TESTNUM, 11
  li t0, MSECCFG_MLPE_
  csrc CSR_MSECCFG_, t0
  la a0, 1f
  jr a0
  .align 2
1:EXPECT_TRAPS(8)

  TEST_PASSFAIL

  # The environment's trap vector reaches this handler by an indirect jump, so
  # with landing pads on it must start with one.
  .align 2
mtvec_handler:
  LPAD(0)
  li t5, CAUSE_SOFTWARE_CHECK_
  csrr t6, mcause
  bne t5, t6, fail
  li t5, 2                     # the landing-pad fault code
  csrr t6, mtval
  bne t5, t6, fail
  csrr t6, mstatus             # the expectation was saved in MPELP
  li t5, MSTATUS_MPELP_
  and t6, t6, t5
  beqz t6, fail
  addi s1, s1, 1
  bnez s2, 1f
  csrc mstatus, t5             # resume with nothing expected
  j 2f
1:addi s2, s2, -1
2:csrw mepc, s0
  mret

RVTEST_CODE_END

  .data
RVTEST_DATA_BEGIN
  TEST_DATA
RVTEST_DATA_END
