#pragma once

#include "core/bits.hpp"

/// The fixed memory map and timing constants of the mym machine
/// (BEH-MEM-001, BEH-TIME-002).
namespace mym::platform {

inline constexpr u64 power_base = 0x0010'0000;
inline constexpr u64 power_size = 0x1000;

inline constexpr u64 clint_base = 0x0200'0000;
inline constexpr u64 clint_size = 0x1'0000;

inline constexpr u64 plic_base = 0x0c00'0000;
inline constexpr u64 plic_size = 0x60'0000;
/// The highest interrupt source number of the PLIC.
inline constexpr u32 plic_sources = 31;

inline constexpr u64 uart_base = 0x1000'0000;
inline constexpr u64 uart_size = 0x100;
inline constexpr u32 uart_interrupt = 10;

/// The virtio-mmio slots, one after another (BEH-DEV-070). Slot n, counted
/// from 0, raises the interrupt source virtio_interrupt + n.
inline constexpr u64 virtio_base = 0x1000'1000;
inline constexpr u64 virtio_slot_size = 0x1000;
inline constexpr u32 virtio_slots = 8;
inline constexpr u32 virtio_interrupt = 1;
/// How many disks a machine may have (BEH-DEV-060).
inline constexpr u32 max_disks = 4;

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

/// The ISA string reported in the device tree, in canonical order, and the
/// same extensions one by one. The differential tests configure the reference
/// simulator from the same list (tests/guest/run_guest_tests.py).
inline constexpr const char* isa_string =
    "rv64imafdc_zicbom_zicbop_zicboz_zicclsm_zicfilp_zicntr_zicond_zicsr_zifencei_zihintntl"
    "_zihintpause_zihpm_zimop_zawrs_zfa_zfhmin_zca_zcb_zcd_zcmop_zba_zbb_zbc_zbkb_zbkc_zbkx_zbs"
    "_zknd_zkne_zknh_sstc_svade";
inline constexpr const char* isa_extensions[] = {
    "i",           "m",       "a",       "f",      "d",      "c",      "zicbom",   "zicbop",
    "zicboz",      "zicclsm", "zicfilp", "zicntr", "zicond", "zicsr",  "zifencei", "zihintntl",
    "zihintpause", "zihpm",   "zimop",   "zawrs",  "zfa",    "zfhmin", "zca",      "zcb",
    "zcd",         "zcmop",   "zba",     "zbb",    "zbc",    "zbkb",   "zbkc",     "zbkx",
    "zbs",         "zknd",    "zkne",    "zknh",   "sstc",   "svade",
};

/// The block size of the cache-block instructions, in bytes.
inline constexpr u32 cache_block_size = 64;

inline constexpr u64 page_size = 4096;
inline constexpr unsigned page_shift = 12;

} // namespace mym::platform
