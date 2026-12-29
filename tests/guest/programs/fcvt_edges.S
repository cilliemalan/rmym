# Every float-to-integer conversion, under every static rounding mode, on
# values at and around the limits of each integer type, with NaNs and
# infinities (BEH-FP-002, VER-FP-002). There is nothing to check in the guest:
# the differential test compares every result and every flag with Spike.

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
  .irp conversion, fcvt.w.d, fcvt.wu.d, fcvt.l.d, fcvt.lu.d
  \conversion a0, fa0, \rm
  frflags a1
  fsflags x0
  .endr
  .irp conversion, fcvt.w.s, fcvt.wu.s, fcvt.l.s, fcvt.lu.s
  \conversion a0, fa1, \rm
  frflags a1
  fsflags x0
  .endr
  .endr

  addi s0, s0, 8
  bne s0, s1, next_value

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
  both 0x0000000000000001     # smallest subnormal
  both 0x0010000000000000     # smallest normal
  both 0x3fd0000000000000     # 0.25
  both 0x3fe0000000000000     # 0.5
  both 0x3fe8000000000000     # 0.75
  both 0x3ff0000000000000     # 1
  both 0x3ff8000000000000     # 1.5
  both 0x4004000000000000     # 2.5
  both 0x400c000000000000     # 3.5
  both 0x41dfffffff800000     # 2^31 - 2
  both 0x41dfffffffa00000     # 2^31 - 1.5
  both 0x41dfffffffc00000     # 2^31 - 1
  both 0x41dfffffffe00000     # 2^31 - 0.5
  both 0x41dfffffffffffff     # just below 2^31
  both 0x41e0000000000000     # 2^31
  both 0x41e0000000000001     # just above 2^31
  both 0x41e0000000100000     # 2^31 + 0.5
  both 0x41e0000000200000     # 2^31 + 1
  both 0x41efffffffc00000     # 2^32 - 2
  both 0x41efffffffe00000     # 2^32 - 1
  both 0x41effffffff00000     # 2^32 - 0.5
  both 0x41efffffffffffff     # just below 2^32
  both 0x41f0000000000000     # 2^32
  both 0x41f0000000080000     # 2^32 + 0.5
  both 0x432fffffffffffff     # 2^52 - 0.5... the largest with a fraction
  both 0x4330000000000000     # 2^52
  both 0x43dfffffffffffff     # just below 2^63
  both 0x43e0000000000000     # 2^63
  both 0x43e0000000000001     # just above 2^63
  both 0x43efffffffffffff     # just below 2^64
  both 0x43f0000000000000     # 2^64
  both 0x43f0000000000001     # just above 2^64
  both 0x47efffffe0000000     # largest single
  both 0x7fefffffffffffff     # largest double
  both 0x7ff0000000000000     # infinity
  both 0x7ff8000000000000     # quiet NaN
  both 0x7ff0000000000001     # signalling NaN
  both 0x7ffc000000001234     # quiet NaN with a payload
values_end:

RVTEST_DATA_END
