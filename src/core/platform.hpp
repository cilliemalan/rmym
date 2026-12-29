#pragma once

#include "core/bits.hpp"

/// The fixed memory map and timing constants of the mym machine
/// (BEH-MEM-001, BEH-TIME-002).
namespace mym::platform {

inline constexpr u64 power_base = 0x0010'0000;
inline constexpr u64 power_size = 0x1000;

inline constexpr u64 clint_base = 0x0200'0000;
inline constexpr u64 clint_size = 0x1'0000;

inline constexpr u64 uart_base = 0x1000'0000;
inline constexpr u64 uart_size = 0x100;

inline constexpr u64 ram_base = 0x8000'0000;

inline constexpr u64 mib = u64{1} << 20;
inline constexpr u64 min_ram_mib = 1;
inline constexpr u64 max_ram_mib = u64{64} * 1024;
inline constexpr u64 default_ram_mib = 256;

/// Nominal frequency of the guest timer, as reported in the device tree.
inline constexpr u32 timer_frequency = 10'000'000;
inline constexpr u32 default_instructions_per_tick = 100;

/// Nominal UART input clock reported in the device tree. It has no effect.
inline constexpr u32 uart_clock_frequency = 3'686'400;

/// The ISA string reported in the device tree, in canonical order.
inline constexpr const char* isa_string =
    "rv64imafdc_zicclsm_zicfilp_zicntr_zicsr_zifencei_zihpm_zba_zbb_zbc_zbs";

inline constexpr u64 page_size = 4096;
inline constexpr unsigned page_shift = 12;

} // namespace mym::platform
