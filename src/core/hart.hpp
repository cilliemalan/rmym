#pragma once

#include <atomic>
#include <cfenv>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

#include "core/bits.hpp"
#include "core/bus.hpp"
#include "core/platform.hpp"

namespace mym {

/// An instruction, as the decoder names it (decode.hpp).
enum class Op : u16;

class Sbi;

/// CSR addresses.
namespace csr {
inline constexpr u32 fflags = 0x001;
inline constexpr u32 frm = 0x002;
inline constexpr u32 fcsr = 0x003;
inline constexpr u32 sstatus = 0x100;
inline constexpr u32 sie = 0x104;
inline constexpr u32 stvec = 0x105;
inline constexpr u32 scounteren = 0x106;
inline constexpr u32 senvcfg = 0x10a;
inline constexpr u32 sscratch = 0x140;
inline constexpr u32 sepc = 0x141;
inline constexpr u32 scause = 0x142;
inline constexpr u32 stval = 0x143;
inline constexpr u32 sip = 0x144;
inline constexpr u32 stimecmp = 0x14d;
inline constexpr u32 satp = 0x180;
inline constexpr u32 cycle = 0xc00;
inline constexpr u32 time = 0xc01;
inline constexpr u32 instret = 0xc02;
inline constexpr u32 hpmcounter3 = 0xc03;
inline constexpr u32 hpmcounter31 = 0xc1f;
inline constexpr u32 mstatus = 0x300;
inline constexpr u32 misa = 0x301;
inline constexpr u32 medeleg = 0x302;
inline constexpr u32 mideleg = 0x303;
inline constexpr u32 mie = 0x304;
inline constexpr u32 mtvec = 0x305;
inline constexpr u32 mcounteren = 0x306;
inline constexpr u32 menvcfg = 0x30a;
inline constexpr u32 mcountinhibit = 0x320;
inline constexpr u32 mhpmevent3 = 0x323;
inline constexpr u32 mhpmevent31 = 0x33f;
inline constexpr u32 mscratch = 0x340;
inline constexpr u32 mepc = 0x341;
inline constexpr u32 mcause = 0x342;
inline constexpr u32 mtval = 0x343;
inline constexpr u32 mip = 0x344;
inline constexpr u32 pmpcfg0 = 0x3a0;
inline constexpr u32 pmpcfg2 = 0x3a2;
inline constexpr u32 pmpaddr0 = 0x3b0;
inline constexpr u32 pmpaddr15 = 0x3bf;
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

/// Privilege modes, numbered as in mstatus.MPP.
namespace privilege {
inline constexpr u32 user = 0;
inline constexpr u32 supervisor = 1;
inline constexpr u32 machine = 3;
} // namespace privilege

/// Fields of mstatus. sstatus is the subset in `sstatus_mask`.
namespace mstatus {
inline constexpr u64 sie = u64{1} << 1;
inline constexpr u64 mie = u64{1} << 3;
inline constexpr u64 spie = u64{1} << 5;
inline constexpr u64 mpie = u64{1} << 7;
inline constexpr u64 spp = u64{1} << 8;
inline constexpr u64 mpp = u64{3} << 11;
inline constexpr unsigned mpp_shift = 11;
inline constexpr u64 fs = u64{3} << 13;
inline constexpr u64 mprv = u64{1} << 17;
inline constexpr u64 sum = u64{1} << 18;
inline constexpr u64 mxr = u64{1} << 19;
inline constexpr u64 tvm = u64{1} << 20;
inline constexpr u64 tw = u64{1} << 21;
inline constexpr u64 tsr = u64{1} << 22;
inline constexpr u64 spelp = u64{1} << 23;
inline constexpr u64 uxl = u64{3} << 32;
inline constexpr u64 sxl = u64{3} << 34;
inline constexpr u64 mpelp = u64{1} << 41;
inline constexpr u64 sd = u64{1} << 63;
/// The writable fields that sstatus shows.
inline constexpr u64 sstatus_mask = sie | spie | spp | fs | sum | mxr | spelp;
} // namespace mstatus

/// Interrupt bits of mip and mie, which are also the interrupt cause numbers.
namespace interrupt {
inline constexpr unsigned supervisor_software = 1;
inline constexpr unsigned machine_software = 3;
inline constexpr unsigned supervisor_timer = 5;
inline constexpr unsigned machine_timer = 7;
inline constexpr unsigned supervisor_external = 9;
inline constexpr unsigned machine_external = 11;
inline constexpr u64 ssi = u64{1} << supervisor_software;
inline constexpr u64 msi = u64{1} << machine_software;
inline constexpr u64 sti = u64{1} << supervisor_timer;
inline constexpr u64 mti = u64{1} << machine_timer;
inline constexpr u64 sei = u64{1} << supervisor_external;
inline constexpr u64 mei = u64{1} << machine_external;
inline constexpr u64 supervisor = ssi | sti | sei;
inline constexpr u64 machine = msi | mti | mei;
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
inline constexpr u64 user_ecall = 8;
inline constexpr u64 supervisor_ecall = 9;
inline constexpr u64 machine_ecall = 11;
inline constexpr u64 fetch_page_fault = 12;
inline constexpr u64 load_page_fault = 13;
inline constexpr u64 store_page_fault = 15;
inline constexpr u64 software_check = 18;
inline constexpr u64 interrupt_flag = u64{1} << 63;
} // namespace cause

/// Fields of menvcfg; senvcfg has those below `stce`.
namespace envcfg {
inline constexpr u64 fiom = u64{1} << 0;
inline constexpr u64 lpe = u64{1} << 2;
inline constexpr u64 cbie = u64{3} << 4;
inline constexpr u64 cbcfe = u64{1} << 6;
inline constexpr u64 cbze = u64{1} << 7;
inline constexpr u64 stce = u64{1} << 63;
} // namespace envcfg

/// The landing-pad enable bit of mseccfg.
inline constexpr u64 mseccfg_mlpe = u64{1} << 10;

/// The mtval of a software-check exception raised for a missing landing pad.
inline constexpr u64 landing_pad_fault = 2;

/// Fields of satp. Address-space identifiers are not implemented
/// (BEH-ARCH-005).
namespace satp {
inline constexpr unsigned mode_shift = 60;
inline constexpr u64 mode_bare = 0;
inline constexpr u64 mode_sv39 = 8;
inline constexpr u64 ppn = (u64{1} << 44) - 1;
} // namespace satp

/// Fields of a PMP configuration byte.
namespace pmp {
inline constexpr u8 r = 0x01;
inline constexpr u8 w = 0x02;
inline constexpr u8 x = 0x04;
inline constexpr u8 a = 0x18;
inline constexpr u8 a_off = 0x00;
inline constexpr u8 a_tor = 0x08;
inline constexpr u8 a_na4 = 0x10;
inline constexpr u8 a_napot = 0x18;
inline constexpr u8 lock = 0x80;
inline constexpr unsigned entries = 16;
} // namespace pmp

/// The kinds of memory access, which are also bits of a permission mask.
enum class Access : u8 {
    read = 1,
    write = 2,
    execute = 4,
};

/// The size of the block the cache-block instructions work on (Zicbom,
/// Zicboz).
inline constexpr u64 cache_block_size = platform::cache_block_size;

/// The state of a hart that both tiers share (IMP-SEAM-001): what the
/// interpreter reads and writes directly, and compiled code will address by
/// offset. It is a standard-layout structure so that those offsets are
/// defined, and the assertions below it fix the ones that matter.
///
/// Only the hart's own thread touches it while a slice runs, except `stop_at`
/// and the external interrupt lines.
///
/// Code outside the hart that changes `privilege`, `mstatus`, `satp` or the
/// PMP registers directly must call Hart::context_changed afterwards.
struct HartState {
    /// One entry of the software TLB (IMP-MEM-001, IMP-MEM-002). A tag holds
    /// the virtual page number that may be accessed that way without the slow
    /// path, or `no_page`. The valid tags of an entry are equal.
    struct TlbEntry {
        u64 read_tag;
        u64 write_tag;
        u64 execute_tag;
        /// The host memory of the page.
        u8* page;
    };
    static constexpr u64 no_page = ~u64{0};
    static constexpr std::size_t tlb_entries = 512;
    /// One TLB for each way an access can be made: from U-mode, from S-mode
    /// without and with mstatus.SUM, and from M-mode. Changing mode, the mode
    /// data accesses use (mstatus.MPRV), or SUM then selects another TLB
    /// instead of flushing one.
    static constexpr std::size_t tlb_modes = 4;

    u64 x[32] = {};
    /// Floating-point registers as raw 64-bit patterns; narrower values are
    /// NaN-boxed.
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

    /// The privilege mode: privilege::user, supervisor or machine.
    u32 privilege = privilege::machine;

    /// mstatus without the hardwired and derived fields; see csr_read.
    /// sstatus is a view of it.
    u64 mstatus = 0;
    u64 mtvec = 0;
    u64 mscratch = 0;
    u64 mepc = 0;
    u64 mcause = 0;
    u64 mtval = 0;
    /// sie is a view of mie.
    u64 mie = 0;
    /// The bits of mip that software sets: SSIP, and STIP and SEIP as M-mode
    /// writes them. The other bits are derived; see pending_interrupts.
    u64 mip = 0;
    u64 medeleg = 0;
    u64 mideleg = 0;
    u64 mcounteren = 0;
    u64 menvcfg = 0;
    u64 mseccfg = 0;
    /// minstret and mcycle are the retired-instruction count plus these.
    u64 minstret_offset = 0;
    u64 mcycle_offset = 0;

    u64 stvec = 0;
    u64 sscratch = 0;
    u64 sepc = 0;
    u64 scause = 0;
    u64 stval = 0;
    u64 scounteren = 0;
    u64 senvcfg = 0;
    u64 satp = 0;
    /// The supervisor timer comparator (Sstc).
    u64 stimecmp = 0;

    u64 pmpaddr[pmp::entries] = {};
    u8 pmpcfg[pmp::entries] = {};

    /// CLINT state for this hart. `mtime` is the clock in ticks plus this
    /// offset, which a guest write to `mtime` changes.
    u64 mtime_offset = 0;
    u64 mtimecmp = 0;
    bool msip = false;
    /// The levels of the external interrupt lines, driven by the PLIC.
    std::atomic<bool> meip{false};
    std::atomic<bool> seip{false};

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
    /// The physical address reserved.
    u64 reservation_address = 0;
    u64 reservation_value = 0;

    TlbEntry tlb[tlb_modes][tlb_entries];
};

static_assert(std::is_standard_layout_v<HartState>);
static_assert(offsetof(HartState, x) == 0);
static_assert(offsetof(HartState, f) == 256);
static_assert(offsetof(HartState, pc) == 512);
static_assert(offsetof(HartState, clock) == 520);
// Compiled code reads stop_at with a plain load, as the interpreter's relaxed
// load is.
static_assert(sizeof(std::atomic<u64>) == sizeof(u64) && std::atomic<u64>::is_always_lock_free);
static_assert(sizeof(HartState::TlbEntry) == 32);

/// One hart: its state and the interpreter that advances it.
class Hart : public HartState {
public:
    /// A store an instruction made, as the trace reports it.
    struct LoggedStore {
        /// The virtual address the instruction stored to.
        u64 address;
        u64 value;
        unsigned size;
    };

    Hart(u32 id, Bus& bus, u32 instructions_per_tick);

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

    /// Whether the current privilege mode may access a CSR that exists: its
    /// address allows the mode, and whatever gates it (the counter enables,
    /// mstatus.TVM, menvcfg.STCE) is open.
    bool csr_permitted(u32 address) const noexcept;

    /// Takes a trap: an exception, or an interrupt if `cause` has
    /// cause::interrupt_flag set, in S-mode if it is delegated and in M-mode
    /// otherwise. Costs one unit of guest time.
    void take_trap(u64 cause, u64 tval) noexcept;

    /// The value of mip.
    u64 pending_interrupts() const noexcept;

    /// The interrupts that are pending, enabled, and may be taken in the
    /// current privilege mode.
    u64 deliverable_interrupts() const noexcept;

    /// Takes the highest-priority interrupt among `ready`, which must be a
    /// non-empty subset of deliverable_interrupts().
    void take_interrupt(u64 ready) noexcept;

    /// With a landing pad expected, checks that the instruction at pc is one.
    /// Returns true if it is and execution may proceed; otherwise takes the
    /// trap and returns false.
    bool check_landing_pad();

    u64 mtime() const noexcept { return clock / instructions_per_tick_ + mtime_offset; }

    /// Sets what mtime reads now. It goes on advancing with the clock.
    void set_mtime(u64 value) noexcept { mtime_offset = value - clock / instructions_per_tick_; }

    /// The smallest value of `clock` beyond the present at which a timer
    /// interrupt becomes pending, or UINT64_MAX if there is none. With
    /// `enabled_only`, only timers whose interrupt is enabled in mie count:
    /// those can end a wait.
    u64 next_timer_event(bool enabled_only) const noexcept;

    /// Moves guest time forward to `clock_value` without retiring anything.
    void skip_to(u64 clock_value) noexcept;

    /// Makes run() return at the next instruction boundary. Safe from any
    /// thread and from a signal handler.
    void end_burst() noexcept { stop_at.store(0, std::memory_order_relaxed); }

    u64 retired() const noexcept { return clock - unretired; }

    /// Forgets every cached translation.
    void flush_tlb() noexcept;

    /// Brings what the hart derives from `privilege`, `mstatus`, `satp` and
    /// the PMP registers up to date, and forgets cached translations.
    void context_changed() noexcept;

    /// Translates a virtual address as an access of the given kind by this
    /// hart would be now, without changing anything (INT-DBG). Returns false
    /// if the access would fault.
    bool translate(u64 address, Access access, u64& physical) const noexcept;

    /// The 32 bits at pc as the hart would fetch them, of which a compressed
    /// instruction is the low 16; false if the fetch would fault. Changes
    /// nothing.
    bool peek_instruction(u32& instruction) const noexcept;

    /// While store logging is on, every store an instruction makes is added
    /// to logged_stores(), for the trace. It slows stores down.
    void set_store_logging(bool enabled) noexcept;
    std::vector<LoggedStore>& logged_stores() noexcept { return logged_stores_; }

    /// Says that `size` bytes of RAM at a physical address, now at `bytes`,
    /// were written on this hart's behalf by something other than a store of
    /// its own: the SBI. They are logged for the trace like a store, at that
    /// physical address, eight bytes at a time.
    void note_stored(u64 physical, const u8* bytes, std::size_t size);

    /// Gives the hart the SBI that answers its environment calls from S-mode,
    /// or none, in which case they trap as the architecture says
    /// (BEH-SBI-001). The SBI must outlive the hart's use of it.
    void set_sbi(Sbi* sbi) noexcept { sbi_ = sbi; }

    /// Saves the calling thread's floating-point environment and installs the
    /// guest's: its rounding mode, and no exception flags raised. Guest
    /// arithmetic then accrues its flags in the host FPU (ADR-0002).
    void enter_host_fp() noexcept;

    /// Moves the host's exception flags into `fflags` and restores the
    /// environment enter_host_fp saved (INT-C-005).
    void leave_host_fp() noexcept;

private:
    /// What a page-table walk found.
    struct Mapping {
        u64 physical = 0;
        /// The Access kinds the page allows the privilege mode walked for.
        u8 permissions = 0;
    };

    /// The first TLB of a privilege mode: U 0, S 1 (and 2 with SUM), M 3.
    static constexpr std::size_t tlb_index(u32 mode) noexcept { return mode; }

    bool fp_enabled() const noexcept { return (mstatus & mstatus::fs) != 0; }
    void set_fp_dirty() noexcept { mstatus |= mstatus::fs; }
    bool landing_pads_enabled() const noexcept {
        const u64 enabled = privilege == privilege::machine      ? mseccfg & mseccfg_mlpe
                            : privilege == privilege::supervisor ? menvcfg & envcfg::lpe
                                                                 : senvcfg & envcfg::lpe;
        return enabled != 0;
    }
    /// Whether the current mode may use a cache-block instruction that the
    /// given envcfg field enables.
    bool envcfg_allows(u64 field) const noexcept;

    void set_privilege(u32 mode) noexcept;
    void write_mstatus(u64 value) noexcept;
    void select_tlbs() noexcept;
    bool timer_pending(u64 compare) const noexcept { return mtime() >= compare; }
    u64 timer_deadline(u64 compare) const noexcept;

    bool begin_rounding(unsigned rm) noexcept;
    void end_rounding() noexcept;
    void apply_rounding_mode() noexcept;

    // Address translation and protection; see mmu.cpp.
    u32 access_privilege(Access access) const noexcept {
        return access == Access::execute ? privilege : data_privilege_;
    }
    u64 walk(u64 address, Access access, u32 mode, Mapping& mapping) const noexcept;
    bool pmp_allows(u64 physical, u64 length, Access access, u32 mode) const noexcept;
    u8 pmp_page_permissions(u64 page, u32 mode) const noexcept;
    u64 translate_checked(u64 address, u64 length, Access access, u32 mode,
                          Mapping& mapping) const noexcept;
    bool translate_or_fault(u64 address, u64 length, Access access, Mapping& mapping) noexcept;
    void tlb_fill(u64 address, Access access, const Mapping& mapping);
    bool fetch_slow(u64 address, u32& instruction);
    bool load_slow(u64 address, unsigned size, u64& value);
    bool store_slow(u64 address, unsigned size, u64 value);
    bool access_split(u64 address, unsigned size, Access access, u64& value);
    u8* ram_for(u64 address, unsigned size, Access access, u64& physical);
    bool zero_block(u64 address);
    bool probe_block(u64 address);

    template <typename T>
    bool load_fast(u64 address, T& value) const noexcept;
    template <typename T>
    bool store_fast(u64 address, T value) const noexcept;
    bool fetch_fast(u64 address, u32& instruction) const noexcept;

    /// How a CSR instruction changes the CSR.
    enum class CsrWrite { replace, set, clear };

    void raise(u64 trap_cause, u64 trap_value) noexcept;
    void raise_illegal() noexcept;
    void execute_slow(Op op, u32 instruction, u64 next);
    void load_slowly(u32 instruction, unsigned size, bool is_signed, u64 next);
    void store_slowly(u32 instruction, unsigned size, u64 next);
    bool execute_system(Op op, u64& next);
    bool execute_csr(u32 rd, u32 address, CsrWrite write, u64 operand, bool writes);
    void execute_fp(Op op, u32 instruction, u64 next);
    template <typename T>
    T* atomic_target(u64 address, Access access, u64& physical);
    template <typename T>
    bool load_reserved(u32 rd, u64 address);
    template <typename T>
    bool store_conditional(u32 rd, u64 address, u64 source);
    template <typename T, typename Update>
    bool atomic_update(u32 rd, u64 address, u64 source, Update update);

    u32 id_;
    u32 instructions_per_tick_;
    Bus& bus_;
    Sbi* sbi_ = nullptr;
    /// The TLBs for instruction fetches and for data accesses in the current
    /// mode. They differ in M-mode with mstatus.MPRV set.
    TlbEntry* fetch_tlb_ = tlb[tlb_index(privilege::machine)];
    TlbEntry* data_tlb_ = tlb[tlb_index(privilege::machine)];
    /// The privilege mode data accesses are made with.
    u32 data_privilege_ = privilege::machine;
    /// The physical addresses each PMP entry matches, [first, last), and
    /// whether any entry is switched on. Derived by context_changed.
    u64 pmp_first_[pmp::entries] = {};
    u64 pmp_last_[pmp::entries] = {};
    bool pmp_active_ = false;
    bool store_logging_ = false;
    std::vector<LoggedStore> logged_stores_;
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
