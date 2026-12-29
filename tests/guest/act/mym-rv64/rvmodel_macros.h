# rvmodel_macros.h
# DUT-specific macro definitions for the mym RISC-V machine emulator (milestone 1).
# Derived from config/spike/spike-rv64-m/rvmodel_macros.h in riscv-arch-test.
# SPDX-License-Identifier: BSD-3-Clause

#ifndef _RVMODEL_MACROS_H
#define _RVMODEL_MACROS_H

# mym needs no DUT-specific data.
#define RVMODEL_DATA_SECTION

# mym has the standard machine-mode CSRs.
#define STANDARD_SM_SUPPORTED

##### TERMINATION #####

# The power/reset device (sifive,test1) is at 0x100000. A 32-bit write of
# 0x5555 powers off with exit code 0; 0x3333 | (code << 16) powers off with
# exit code `code`. `mym run` exits with that code.
.EQU MYM_POWER_ADDR, 0x00100000
.EQU MYM_POWER_PASS, 0x00005555
.EQU MYM_POWER_FAIL, 0x00013333 /* exit code 1 */

# Terminate test with a pass indication.
#define RVMODEL_HALT_PASS    \
  li t0, MYM_POWER_ADDR     ;\
  li t1, MYM_POWER_PASS     ;\
  rvmodel_halt_pass_loop:   ;\
    sw t1, 0(t0)            ;\
    j rvmodel_halt_pass_loop

# Terminate test with a fail indication.
#define RVMODEL_HALT_FAIL    \
  li t0, MYM_POWER_ADDR     ;\
  li t1, MYM_POWER_FAIL     ;\
  rvmodel_halt_fail_loop:   ;\
    sw t1, 0(t0)            ;\
    j rvmodel_halt_fail_loop

##### IO #####

# 16550 UART at 0x10000000, byte access only. The transmitter is always
# ready, so the line status register is not polled and no setup is needed.
.EQU MYM_UART_THR, 0x10000000

# Prints a null-terminated string. A pointer to the string is passed in _STR_PTR.
# _R1, _R2, and _R3 are temporary registers.
#define RVMODEL_IO_WRITE_STR(_R1, _R2, _R3, _STR_PTR)   \
  li _R2, MYM_UART_THR         ;\
1:                             ;\
  lbu _R1, 0(_STR_PTR)         ;\
  beqz _R1, 3f                 ;\
  sb _R1, 0(_R2)               ;\
  addi _STR_PTR, _STR_PTR, 1   ;\
  j 1b                         ;\
3:

##### Access Fault #####

# Nothing is mapped at address 0: loads, stores, fetches and atomics there
# raise an access fault.
#define RVMODEL_ACCESS_FAULT_ADDRESS 0x00000000

##### Machine Timer #####

# CLINT at 0x2000000. mtime advances one tick per 100 retired instructions.
#define CLINT_BASE_ADDRESS 0x02000000
#define RVMODEL_MTIME_ADDRESS    (CLINT_BASE_ADDRESS + 0xBFF8)
#define RVMODEL_MTIMECMP_ADDRESS (CLINT_BASE_ADDRESS + 0x4000)

##### Machine Interrupts #####

# Iterations to poll mip for after an interrupt source is set or cleared.
#define RVMODEL_INTERRUPT_LATENCY 16
# Ticks from "now" to a timer interrupt that must not fire before the test
# has finished arming it: 100 ticks are 10000 instructions.
#define RVMODEL_TIMER_INT_SOON_DELAY 100

#define RVMODEL_MSIP_ADDRESS (CLINT_BASE_ADDRESS + 0x0)

# There is no external interrupt source, so RVMODEL_SET_MEXT_INT and
# RVMODEL_CLR_MEXT_INT are not defined (MEI_INTR_IMPL is false in the UDB config).

#endif // _RVMODEL_MACROS_H
