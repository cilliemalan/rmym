#pragma once

#include <atomic>
#include <cfenv>
#include <cstddef>
#include <cstdint>

#include "core/bits.hpp"
#include "core/bus.hpp"
#include "core/platform.hpp"

namespace mym {

/// CSR addresses.
namespace csr {
inline constexpr u32 fflags = 0x001;
inline constexpr u32 frm = 0x002;
inline constexpr u32 fcsr = 0x003;
inline constexpr u32 cycle = 0xc00;
inline constexpr u32 time = 0xc01;
inline constexpr u32 instret = 0xc02;
inline constexpr u32 hpmcounter3 = 0xc03;
inline constexpr u32 hpmcounter31 = 0xc1f;
inline constexpr u32 mstatus = 0x300;
inline constexpr u32 misa = 0x301;
inline constexpr u32 mie = 0x304;
inline constexpr u32 mtvec = 0x305;
inline constexpr u32 mcountinhibit = 0x320;
inline constexpr u32 mhpmevent3 = 0x323;
inline constexpr u32 mhpmevent31 = 0x33f;
inline constexpr u32 mscratch = 0x340;
inline constexpr u32 mepc = 0x341;
inline constexpr u32 mcause = 0x342;
inline constexpr u32 mtval = 0x343;
inline constexpr u32 mip = 0x344;
inline constexpr u32 mseccfg = 0x747;
inline constexpr u32 tselect = 0x7a0;
inline constexpr u32 tdata1 = 0x7a1;
inline constexpr u32 tdata2 = 0x7a2;
inline constexpr u32 tdata3 = 0x7a3;
inline constexpr u32 mcycle = 0xb00;
inline constexpr u32 minstret = 0xb02;
inline constexpr u32 mhpmcounter3 = 0xb03;
inline constexpr u32 mhpmcounter31 = 0xb1f;
inline constexpr u32 mvendorid = 0xf11;
inline constexpr u32 marchid = 0xf12;
inline constexpr u32 mimpid = 0xf13;
inline constexpr u32 mhartid = 0xf14;
inline constexpr u32 mconfigptr = 0xf15;
} // namespace csr

/// Fields of mstatus.
namespace mstatus {
inline constexpr u64 mie = u64{1} << 3;
inline constexpr u64 mpie = u64{1} << 7;
inline constexpr u64 mpp = u64{3} << 11;
inline constexpr u64 fs = u64{3} << 13;
inline constexpr u64 mpelp = u64{1} << 41;
inline constexpr u64 sd = u64{1} << 63;
} // namespace mstatus

/// Interrupt bits of mip and mie, which are also the interrupt cause numbers.
namespace interrupt {
inline constexpr unsigned machine_software = 3;
inline constexpr unsigned machine_timer = 7;
inline constexpr unsigned machine_external = 11;
inline constexpr u64 msi = u64{1} << machine_software;
inline constexpr u64 mti = u64{1} << machine_timer;
inline constexpr u64 mei = u64{1} << machine_external;
} // namespace interrupt

/// Exception cause numbers.
namespace cause {
inline constexpr u64 fetch_access = 1;
inline constexpr u64 illegal_instruction = 2;
inline constexpr u64 breakpoint = 3;
inline constexpr u64 load_misaligned = 4;
inline constexpr u64 load_access = 5;
inline constexpr u64 store_misaligned = 6;
inline constexpr u64 store_access = 7;
inline constexpr u64 machine_ecall = 11;
inline constexpr u64 software_check = 18;
inline constexpr u64 interrupt_flag = u64{1} << 63;
} // namespace cause

/// The landing-pad enable bit of mseccfg.
inline constexpr u64 mseccfg_mlpe = u64{1} << 10;

/// The mtval of a software-check exception raised for a missing landing pad.
inline constexpr u64 landing_pad_fault = 2;

/// One hart: its architectural state and the interpreter that advances it.
///
/// The data members up to `tlb` are the hart state both tiers will share
/// (IMP-SEAM-001); they are public because they are the interface between the
/// tiers, the machine and the tests. Only the hart's own thread touches them
/// while a slice runs, except `stop_at`.
///
/// Milestone 1: the hart implements M-mode only.
class Hart {
public:
    /// One entry of the software TLB (IMP-MEM-001, IMP-MEM-002). A tag holds
    /// the virtual page number that may be accessed that way without the slow
    /// path, or `no_page`.
    struct TlbEntry {
        u64 read_tag;
        u64 write_tag;
        u64 execute_tag;
        /// The host memory of the page.
        u8* page;
    };
    static constexpr u64 no_page = ~u64{0};
    static constexpr std::size_t tlb_entries = 512;

    Hart(u32 id, Bus& bus, u32 instructions_per_tick);

    // --- Architectural state ------------------------------------------------

    u64 x[32] = {};
    /// Floating-point registers as raw 64-bit patterns; single-precision
    /// values are NaN-boxed.
    u64 f[32] = {};
    u64 pc = 0;

    /// Guest time, in instruction units: retired instructions, plus one per
    /// trap taken, plus time skipped waiting for an interrupt. It only moves
    /// forward and is never visible to the guest except through `mtime`
    /// (BEH-TIME-004). Counting traps keeps a guest that traps without
    /// retiring anything from running for ever (BEH-SEC-002).
    u64 clock = 0;
    /// The part of `clock` that is not retired instructions.
    u64 unretired = 0;
    /// run() returns when `clock` reaches this. Stored as 0 by anything that
    /// needs the hart to return to the machine at its next instruction
    /// boundary, from any thread.
    std::atomic<u64> stop_at{0};

    /// mstatus without the hardwired and derived fields; see csr_read.
    u64 mstatus = 0;
    u64 mtvec = 0;
    u64 mscratch = 0;
    u64 mepc = 0;
    u64 mcause = 0;
    u64 mtval = 0;
    u64 mie = 0;
    u64 mseccfg = 0;
    /// minstret and mcycle are the retired-instruction count plus these.
    u64 minstret_offset = 0;
    u64 mcycle_offset = 0;

    /// CLINT state for this hart. `mtime` is the clock in ticks plus this
    /// offset, which a guest write to `mtime` changes.
    u64 mtime_offset = 0;
    u64 mtimecmp = 0;
    bool msip = false;
    /// The level of the external interrupt line. Nothing drives it yet.
    bool meip = false;

    /// Flags accrued in fflags, apart from any still held by the host FPU
    /// while a slice runs.
    u32 fflags = 0;
    u32 frm = 0;

    /// Whether the next instruction must be a landing pad (Zicfilp).
    bool landing_pad_expected = false;
    /// Whether the hart is stalled in WFI.
    bool waiting = false;

    bool reservation_valid = false;
    unsigned reservation_size = 0;
    u64 reservation_address = 0;
    u64 reservation_value = 0;

    TlbEntry tlb[tlb_entries];

    // --- Operations ---------------------------------------------------------

    u32 id() const noexcept { return id_; }

    /// Puts the hart in its reset state (BEH-BOOT-002).
    void reset(u64 entry, u64 device_tree) noexcept;

    /// Interprets instructions until `clock` reaches `stop_at`. The caller
    /// must have installed the guest floating-point environment.
    void run();

    /// Reads a CSR as the guest would from M-mode. Returns false if the CSR
    /// does not exist or cannot be read now.
    bool csr_read(u32 address, u64& value);

    /// Writes a CSR as the guest would from M-mode, legalising the value.
    /// Returns false if the CSR does not exist, is read-only, or cannot be
    /// written now. `retiring` says the write is made by an instruction that
    /// is about to retire, which matters only to the instruction counters.
    bool csr_write(u32 address, u64 value, bool retiring);

    /// Takes a trap: an exception, or an interrupt if `cause` has
    /// cause::interrupt_flag set. Costs one unit of guest time.
    void take_trap(u64 cause, u64 tval) noexcept;

    /// The value of mip.
    u64 pending_interrupts() const noexcept;

    /// Takes the highest-priority interrupt among `ready`, which must be a
    /// non-empty subset of the pending and enabled interrupts.
    void take_interrupt(u64 ready) noexcept;

    /// With a landing pad expected, checks that the instruction at pc is one.
    /// Returns true if it is and execution may proceed; otherwise takes the
    /// trap and returns false.
    bool check_landing_pad();

    u64 mtime() const noexcept { return clock / instructions_per_tick_ + mtime_offset; }

    /// Sets what mtime reads now. It goes on advancing with the clock.
    void set_mtime(u64 value) noexcept { mtime_offset = value - clock / instructions_per_tick_; }

    /// The value of `clock` at which the timer interrupt becomes pending: 0
    /// if it already is, UINT64_MAX if that is never.
    u64 timer_deadline() const noexcept;

    /// Moves guest time forward to `clock_value` without retiring anything.
    void skip_to(u64 clock_value) noexcept;

    /// Makes run() return at the next instruction boundary. Safe from any
    /// thread and from a signal handler.
    void end_burst() noexcept { stop_at.store(0, std::memory_order_relaxed); }

    u64 retired() const noexcept { return clock - unretired; }

    void flush_tlb() noexcept;

    /// Saves the calling thread's floating-point environment and installs the
    /// guest's: its rounding mode, and no exception flags raised. Guest
    /// arithmetic then accrues its flags in the host FPU (ADR-0002).
    void enter_host_fp() noexcept;

    /// Moves the host's exception flags into `fflags` and restores the
    /// environment enter_host_fp saved (INT-C-005).
    void leave_host_fp() noexcept;

private:
    bool fp_enabled() const noexcept { return (mstatus & mstatus::fs) != 0; }
    void set_fp_dirty() noexcept { mstatus |= mstatus::fs; }
    bool landing_pads_enabled() const noexcept { return (mseccfg & mseccfg_mlpe) != 0; }

    bool begin_rounding(unsigned rm) noexcept;
    void end_rounding() noexcept;

    void apply_rounding_mode() noexcept;
    bool tlb_fill(u64 address);
    bool fetch_slow(u64 address, u32& instruction);
    bool load_slow(u64 address, unsigned size, u64& value);
    bool store_slow(u64 address, unsigned size, u64 value);

    template <typename T>
    bool load_fast(u64 address, T& value) const noexcept;
    template <typename T>
    bool store_fast(u64 address, T value) const noexcept;
    bool fetch_fast(u64 address, u32& instruction) const noexcept;

    bool execute_fp(u32 instruction);
    bool execute_fp_fused(u32 instruction);

    u32 id_;
    u32 instructions_per_tick_;
    Bus& bus_;
    /// Whether the host floating-point environment is currently the guest's.
    bool host_fp_active_ = false;
    /// Whether begin_rounding changed the host rounding mode.
    bool rounding_switched_ = false;
    std::fenv_t saved_fp_environment_{};
    /// The cause and address of the fault a slow path reported by returning
    /// false.
    u64 fault_cause_ = 0;
    u64 fault_address_ = 0;
};

} // namespace mym
