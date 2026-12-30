# The parts of Zfa and Zfhmin that mym computes itself rather than on the host
# FPU: conversions to and from half precision, rounding to an integer in
# place, and the modular conversion, under every rounding mode, on values
# around every boundary of the half-precision format (BEH-FP-001, BEH-ISA-002).
# There is nothing to check in the guest: the differential test compares
# every result and every flag with Spike.

#include "riscv_test.h"
#include "test_macros.h"

RVTEST_RV64UF
RVTEST_CODE_BEGIN

  li TESTNUM, 2
  la s0, values
  la s1, values_end

next_value:
  fld fa0, 0(s0)
  fcvt.s.d fa1, fa0, rtz      # the same value in single precision, or near it
  fsflags x0

  .irp rm, rne, rtz, rdn, rup, rmm
  fcvt.h.d fa2, fa0, \rm
  frflags a1
  fsflags x0
  fcvt.h.s fa3, fa1, \rm
  frflags a1
  fsflags x0
  fround.d fa4, fa0, \rm
  froundnx.d fa4, fa0, \rm
  frflags a1
  fsflags x0
  fround.s fa4, fa1, \rm
  froundnx.s fa4, fa1, \rm
  frflags a1
  fsflags x0
  .endr

  # Widening is exact, and the half-precision value moves as bits.
  fcvt.d.h fa4, fa2
  fcvt.s.h fa5, fa3
  fmv.x.h a0, fa2
  fmv.h.x fa4, a0
  frflags a1
  fsflags x0

  fcvtmod.w.d a0, fa0, rtz
  frflags a1
  fsflags x0
  fminm.d fa4, fa0, fa2       # fa2 is not a boxed double: it reads as a NaN
  fmaxm.s fa4, fa1, fa1
  fleq.d a0, fa0, fa0
  fltq.s a0, fa1, fa1
  frflags a1
  fsflags x0

  addi s0, s0, 8
  bne s0, s1, next_value

  # Every constant fli can load.
  .irp value, -1.0, min, 0x1p-16, 0x1p-15, 0x1p-8, 0x1p-7, 0.0625, 0.125, 0.25, 0.3125, 0.375, 0.4375, 0.5, 0.625, 0.75, 0.875, 1.0, 1.25, 1.5, 1.75, 2.0, 2.5, 3.0, 4.0, 8.0, 16.0, 128.0, 256.0, 0x1p15, 0x1p16, inf, nan
  fli.d fa4, \value
  fli.s fa5, \value
  .endr

  RVTEST_PASS

RVTEST_CODE_END

  .data
RVTEST_DATA_BEGIN
  TEST_DATA

  .align 3
values:
  # Each value is followed by its negation.
  .macro both bits
  .dword \bits
  .dword \bits | 0x8000000000000000
  .endm

  both 0x0000000000000000     # 0
  both 0x0000000000000001     # smallest subnormal double
  both 0x36a0000000000000     # smallest subnormal single
  both 0x3e50000000000000     # 2^-26: a quarter of the smallest subnormal half
  both 0x3e60000000000000     # 2^-25: half of it, a tie with zero
  both 0x3e60000000000001     # just above
  both 0x3e68000000000000     # three quarters of it
  both 0x3e70000000000000     # 2^-24: the smallest subnormal half
  both 0x3e78000000000000     # one and a half of them, a tie
  both 0x3e7c000000000000     # one and three quarters
  both 0x3f0ff80000000000     # the largest subnormal half
  both 0x3f0ffc0000000000     # halfway from it to the smallest normal
  both 0x3f0ffe0000000000     # three quarters of the way
  both 0x3f0ffffffffffff      # a short pattern: a small subnormal double
  both 0x3f0fffffffffffff     # just below the smallest normal half
  both 0x3f10000000000000     # 2^-14: the smallest normal half
  both 0x3f10020000000000     # halfway to the next
  both 0x3fd0000000000000     # 0.25
  both 0x3fe0000000000000     # 0.5
  both 0x3fe0000000000001     # just above
  both 0x3fe8000000000000     # 0.75
  both 0x3fefffffffffffff     # just below 1
  both 0x3ff0000000000000     # 1
  both 0x3ff0020000000000     # 1 + 2^-11: a tie between two halves
  both 0x3ff0020000000001     # just above the tie
  both 0x3ff0060000000000     # 1 + 3 * 2^-11: a tie the other way
  both 0x3ff8000000000000     # 1.5
  both 0x4004000000000000     # 2.5
  both 0x400c000000000000     # 3.5
  both 0x40effc0000000000     # 65504: the largest half
  both 0x40effdffffffffff     # just below halfway to 2^16
  both 0x40effe0000000000     # 65520: halfway
  both 0x40efffffffffffff     # just below 2^16
  both 0x40f0000000000000     # 2^16
  both 0x41dfffffffc00000     # 2^31 - 1
  both 0x41e0000000000000     # 2^31
  both 0x41e0000000100000     # 2^31 + 0.5
  both 0x41f0000000000000     # 2^32
  both 0x41f0000000100000     # 2^32 + 1
  both 0x432fffffffffffff     # the largest double with a fraction
  both 0x4330000000000001     # 2^52 + 1
  both 0x43e0000000000001     # just above 2^63
  both 0x4500000000012345     # an integer far beyond 64 bits
  both 0x47efffffe0000000     # the largest single
  both 0x7fefffffffffffff     # the largest double
  both 0x7ff0000000000000     # infinity
  both 0x7ff8000000000000     # quiet NaN
  both 0x7ff0000000000001     # signalling NaN
  both 0x7ffc000000001234     # quiet NaN with a payload
values_end:

RVTEST_DATA_END
