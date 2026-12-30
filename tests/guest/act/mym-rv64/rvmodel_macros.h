# rvmodel_macros.h
# DUT-specific macro definitions for the mym RISC-V machine emulator (milestone 2).
# Derived from config/spike/spike-rv64-m/rvmodel_macros.h in riscv-arch-test.
# SPDX-License-Identifier: BSD-3-Clause

#ifndef _RVMODEL_MACROS_H
#define _RVMODEL_MACROS_H

# mym needs no DUT-specific data.
#define RVMODEL_DATA_SECTION

# mym has the standard machine-mode CSRs.
#define STANDARD_SM_SUPPORTED

##### STARTUP #####

# Prepares the external interrupt source, in M-mode before anything else. The
# UART (PLIC source 10) raises its transmitter-empty interrupt the moment that
# interrupt is enabled, and holds it until the interrupt identification
# register is read, which no test does. With priority 1 and both contexts'
# thresholds at their reset value of 0, the source is pending in the PLIC from
# here on, and an external interrupt is raised and cleared just by enabling
# and disabling the source for a context: see "Machine Interrupts" below.
.EQU MYM_UART_IER, 0x10000001
.EQU MYM_UART_IER_THRE, 0x02
.EQU MYM_PLIC_SOURCE, 10
.EQU MYM_PLIC_PRIORITY, 0x0C000000 + 4 * MYM_PLIC_SOURCE
.EQU MYM_PLIC_ENABLE_M, 0x0C002000 /* context 0: M-mode */
.EQU MYM_PLIC_ENABLE_S, 0x0C002080 /* context 1: S-mode */

#define RVMODEL_BOOT              \
  li t0, MYM_UART_IER            ;\
  li t1, MYM_UART_IER_THRE       ;\
  sb t1, 0(t0)                   ;\
  li t0, MYM_PLIC_PRIORITY       ;\
  li t1, 1                       ;\
  sw t1, 0(t0)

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

# Machine external interrupt: enable or disable the UART's source for the
# PLIC's M-mode context (see RVMODEL_BOOT). The _M flavours run in M-mode and
# write the register themselves. The others run in S-mode or U-mode, possibly
# with translation on, so they ask the test's M-mode handler (T-SBI) to store
# a2 at a1.
#define RVMODEL_SET_MEXT_INT_M(_R1, _R2)  \
  li _R1, 1 << MYM_PLIC_SOURCE           ;\
  li _R2, MYM_PLIC_ENABLE_M              ;\
  sw _R1, 0(_R2)

#define RVMODEL_CLR_MEXT_INT_M(_R1, _R2)  \
  li _R2, MYM_PLIC_ENABLE_M              ;\
  sw zero, 0(_R2)

#define RVMODEL_SET_MEXT_INT(_R1, _R2)    \
  li a1, MYM_PLIC_ENABLE_M               ;\
  li a2, 1 << MYM_PLIC_SOURCE            ;\
  RVTEST_TSBI_SW

#define RVMODEL_CLR_MEXT_INT(_R1, _R2)    \
  li a1, MYM_PLIC_ENABLE_M               ;\
  li a2, 0                               ;\
  RVTEST_TSBI_SW

##### Supervisor Interrupts #####

# Supervisor external interrupt: the same source, for the PLIC's S-mode
# context. Supervisor software interrupts need no macro: the tests set
# mip.SSIP.
#define RVMODEL_SET_SEXT_INT_M(_R1, _R2)  \
  li _R1, 1 << MYM_PLIC_SOURCE           ;\
  li _R2, MYM_PLIC_ENABLE_S              ;\
  sw _R1, 0(_R2)

#define RVMODEL_CLR_SEXT_INT_M(_R1, _R2)  \
  li _R2, MYM_PLIC_ENABLE_S              ;\
  sw zero, 0(_R2)

#define RVMODEL_SET_SEXT_INT(_R1, _R2)    \
  li a1, MYM_PLIC_ENABLE_S               ;\
  li a2, 1 << MYM_PLIC_SOURCE            ;\
  RVTEST_TSBI_SW

#define RVMODEL_CLR_SEXT_INT(_R1, _R2)    \
  li a1, MYM_PLIC_ENABLE_S               ;\
  li a2, 0                               ;\
  RVTEST_TSBI_SW

#endif // _RVMODEL_MACROS_H
