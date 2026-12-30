#include "core/hart.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

#include "core/fp.hpp"
#include "core/jit/ir.hpp"
#include "core/jit/jit.hpp"
#include "core/snapshot.hpp"

namespace mym {

namespace {

// misa: 64-bit, with A, B, C, D, F, I, M, S and U.
constexpr u64 misa_value = (u64{2} << 62) | (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) |
                           (1u << 5) | (1u << 8) | (1u << 12) | (1u << 18) | (1u << 20);

constexpr u64 xl_64 = 2;
constexpr u64 mstatus_writable = mstatus::sstatus_mask | mstatus::mie | mstatus::mpie |
                                 mstatus::mpp | mstatus::mprv | mstatus::tvm | mstatus::tw |
                                 mstatus::tsr | mstatus::mpelp;
constexpr u64 mie_writable = interrupt::machine | interrupt::supervisor;
constexpr u64 menvcfg_writable =
    envcfg::fiom | envcfg::lpe | envcfg::cbie | envcfg::cbcfe | envcfg::cbze | envcfg::stce;
constexpr u64 senvcfg_writable =
    envcfg::fiom | envcfg::lpe | envcfg::cbie | envcfg::cbcfe | envcfg::cbze;
constexpr u64 counteren_writable = 0xffff'ffffu;
constexpr u64 time_enable = u64{1} << 1;

/// The exceptions that can be delegated to S-mode: every one the machine can
/// raise except an environment call from M-mode.
constexpr u64 medeleg_writable =
    (u64{1} << cause::fetch_access) | (u64{1} << cause::illegal_instruction) |
    (u64{1} << cause::breakpoint) | (u64{1} << cause::load_misaligned) |
    (u64{1} << cause::load_access) | (u64{1} << cause::store_misaligned) |
    (u64{1} << cause::store_access) | (u64{1} << cause::user_ecall) |
    (u64{1} << cause::supervisor_ecall) | (u64{1} << cause::fetch_page_fault) |
    (u64{1} << cause::load_page_fault) | (u64{1} << cause::store_page_fault) |
    (u64{1} << cause::software_check);

/// Physical addresses have 56 bits, and a pmpaddr register holds bits 55:2.
constexpr u64 pmpaddr_writable = (u64{1} << 54) - 1;

constexpr u32 pmpaddr63 = csr::pmpaddr0 + 63;
constexpr u32 pmpcfg14 = csr::pmpcfg0 + 14;

constexpr u64 never = std::numeric_limits<u64>::max();

constexpr bool in_range(u32 address, u32 first, u32 last) noexcept {
    return address >= first && address <= last;
}

/// The performance-monitoring CSRs, which exist and read as zero
/// (BEH-ARCH-003).
constexpr bool is_hpm(u32 address) noexcept {
    return in_range(address, csr::hpmcounter3, csr::hpmcounter31) ||
           in_range(address, csr::mhpmcounter3, csr::mhpmcounter31) ||
           in_range(address, csr::mhpmevent3, csr::mhpmevent31);
}

/// A cache-block-invalidate enable field with its reserved value made legal.
constexpr u64 legal_envcfg(u64 value) noexcept {
    return (value & envcfg::cbie) == (u64{2} << 4) ? value & ~envcfg::cbie : value;
}

constexpr u64 field_if(bool condition, u64 field) noexcept {
    return condition ? field : 0;
}

} // namespace

Hart::Hart(u32 id, Bus& bus, u32 instructions_per_tick)
    : id_(id), instructions_per_tick_(instructions_per_tick), bus_(bus) {
    flush_tlb();
    forget_compiled();
    refresh_jit_context();
}

void Hart::reset(u64 entry, u64 device_tree) noexcept {
    std::fill(std::begin(x), std::end(x), u64{0});
    std::fill(std::begin(f), std::end(f), u64{0});
    pc = entry;
    x[10] = id_;
    x[11] = device_tree;

    clock = 0;
    unretired = 0;
    stop_at.store(0, std::memory_order_relaxed);
    // Nothing asked of the hart outlives a reset, except that the frontend
    // asked the next slice to stop.
    posted.fetch_and(post::stop, std::memory_order_seq_cst);
    fence_targets_ = 0;
    hsm_state.store(hsm::started, std::memory_order_relaxed);
    start_pc = 0;
    start_opaque = 0;

    privilege = privilege::machine;
    mstatus = 0;
    mtvec = 0;
    mscratch = 0;
    mepc = 0;
    mcause = 0;
    mtval = 0;
    mie = 0;
    mip = 0;
    medeleg = 0;
    mideleg = 0;
    mcounteren = 0;
    menvcfg = 0;
    mseccfg = 0;
    minstret_offset = 0;
    mcycle_offset = 0;
    stvec = 0;
    sscratch = 0;
    sepc = 0;
    scause = 0;
    stval = 0;
    scounteren = 0;
    senvcfg = 0;
    satp = 0;
    stimecmp = 0;
    std::fill(std::begin(pmpaddr), std::end(pmpaddr), u64{0});
    std::fill(std::begin(pmpcfg), std::end(pmpcfg), u8{0});
    mtime_offset = 0;
    mtimecmp = 0;
    msip = false;
    fflags = 0;
    frm = 0;
    landing_pad_expected = false;
    waiting = false;
    reservation_valid = false;
    logged_stores_.clear();
    context_changed();
    forget_compiled();
    std::fill(std::begin(heat_), std::end(heat_), u16{0});
}

// --- Privilege and translation context ----------------------------------------

void Hart::select_tlbs() noexcept {
    const bool modified = privilege == privilege::machine && (mstatus & mstatus::mprv) != 0;
    data_privilege_ =
        modified ? static_cast<u32>((mstatus & mstatus::mpp) >> mstatus::mpp_shift) : privilege;
    // S-mode has a TLB for each setting of mstatus.SUM, which an operating
    // system changes around every access to user memory.
    const auto tlb_of = [this](u32 mode) {
        const bool with_sum = mode == privilege::supervisor && (mstatus & mstatus::sum) != 0;
        return tlb[tlb_index(mode) + (with_sum ? 1 : 0)];
    };
    fetch_tlb_ = fetch_tlb[fetch_tlb_index(privilege)];
    data_tlb_ = tlb_of(data_privilege_);
    refresh_jit_context();
}

/// Brings `jit_context` up to date: what compiled code is compiled to assume
/// of the hart (IMP-JIT-006). Everything it is made from changes only through
/// select_tlbs or a CSR write.
void Hart::refresh_jit_context() noexcept {
    const auto data_tlb =
        static_cast<u32>(static_cast<std::size_t>(data_tlb_ - tlb[0]) / tlb_entries);
    u32 context = privilege | (data_tlb << jit::context::data_tlb_shift);
    context |= fp_enabled() ? jit::context::fp_enabled : 0;
    context |= frm <= fp::rounding::nearest_max_magnitude ? jit::context::frm_valid : 0;
    context |= landing_pads_enabled() ? jit::context::landing_pads : 0;
    jit_context = context;
}

void Hart::set_privilege(u32 mode) noexcept {
    privilege = mode;
    select_tlbs();
}

void Hart::write_mstatus(u64 value) noexcept {
    const u64 changed = mstatus ^ value;
    mstatus = value;
    if ((changed & mstatus::mxr) != 0) {
        flush_tlb(); // it widens what every cached page may be read for
    }
    select_tlbs();
    if ((changed & (mstatus::mie | mstatus::sie)) != 0) {
        end_burst(); // an interrupt may have become deliverable
    }
}

void Hart::context_changed() noexcept {
    // The address range each PMP entry matches: [first, last).
    pmp_active_ = false;
    for (unsigned index = 0; index < pmp::entries; ++index) {
        u64 first = 0;
        u64 last = 0;
        const u64 address = pmpaddr[index];
        switch (pmpcfg[index] & pmp::a) {
        case pmp::a_tor:
            first = index == 0 ? 0 : pmpaddr[index - 1] << 2;
            last = address << 2;
            break;
        case pmp::a_na4:
            first = address << 2;
            last = first + 4;
            break;
        case pmp::a_napot: {
            const unsigned ones = static_cast<unsigned>(std::countr_one(address));
            first = (address & ~((u64{1} << ones) - 1)) << 2;
            last = first + (u64{8} << ones);
            break;
        }
        default:
            break;
        }
        pmp_first_[index] = first;
        pmp_last_[index] = last;
        pmp_active_ = pmp_active_ || (pmpcfg[index] & pmp::a) != pmp::a_off;
    }
    select_tlbs();
    flush_tlb();
}

void Hart::flush_tlb() noexcept {
    for (auto& mode : tlb) {
        for (TlbEntry& entry : mode) {
            entry = TlbEntry{no_page, no_page, 0, no_page};
        }
    }
    for (auto& mode : fetch_tlb) {
        for (FetchTlbEntry& entry : mode) {
            entry = FetchTlbEntry{no_page, 0};
        }
    }
    tlb_flushed_ = true;
}

void Hart::set_store_logging(bool enabled) noexcept {
    store_logging_ = enabled;
    logged_stores_.clear();
    if (enabled) {
        // Stores to cached pages take the slow path from now on, which logs
        // them. Nothing is forgotten: the trace must not change when the
        // page tables are next consulted (INT-DBG-005).
        for (auto& mode : tlb) {
            for (TlbEntry& entry : mode) {
                if (entry.write_tag != no_page) {
                    entry.guarded_tag = entry.write_tag;
                    entry.write_tag = no_page;
                }
            }
        }
    }
}

void Hart::note_stored(u64 physical, const u8* bytes, std::size_t size) {
    if (!store_logging_) {
        return;
    }
    for (std::size_t offset = 0; offset < size; offset += 8) {
        const unsigned width = static_cast<unsigned>(std::min<std::size_t>(8, size - offset));
        u64 value = 0;
        std::memcpy(&value, bytes + offset, width);
        logged_stores_.push_back(LoggedStore{physical + offset, value, width});
    }
}

bool Hart::envcfg_allows(u64 field) const noexcept {
    switch (privilege) {
    case privilege::machine:
        return true;
    case privilege::supervisor:
        return (menvcfg & field) != 0;
    default:
        return (menvcfg & field) != 0 && (senvcfg & field) != 0;
    }
}

// --- Time and interrupts ----------------------------------------------------

u64 Hart::timer_deadline(u64 compare) const noexcept {
    const u64 per_tick = instructions_per_tick_;
    const u64 now = mtime();
    if (now >= compare) {
        return 0;
    }
    // The clock value at the start of the tick in which mtime reaches compare.
    const u64 tick = clock / per_tick;
    const u64 remaining = compare - now;
    return remaining > never / per_tick - tick ? never : (tick + remaining) * per_tick;
}

u64 Hart::next_timer_event(bool enabled_only) const noexcept {
    u64 next = never;
    const auto consider = [&](u64 compare, u64 enable) {
        if (enabled_only && (mie & enable) == 0) {
            return;
        }
        const u64 deadline = timer_deadline(compare);
        if (deadline > clock) {
            next = std::min(next, deadline);
        }
    };
    consider(mtimecmp, interrupt::mti);
    if ((menvcfg & envcfg::stce) != 0) {
        consider(stimecmp, interrupt::sti);
    }
    return next;
}

void Hart::start_as_asked() noexcept {
    // What the SBI specification leaves a started hart with: its id and the
    // caller's value in a0 and a1, S-mode, no translation and interrupts
    // off. The rest is as the hart was.
    x[10] = id_;
    x[11] = start_opaque;
    pc = start_pc & ~u64{1};
    mstatus &= ~mstatus::sie;
    satp = 0;
    privilege = privilege::supervisor;
    waiting = false;
    landing_pad_expected = false;
    reservation_valid = false;
    context_changed();
    hsm_state.store(hsm::started, std::memory_order_seq_cst);
}

void Hart::skip_to(u64 clock_value) noexcept {
    if (clock_value > clock) {
        unretired += clock_value - clock;
        clock = clock_value;
    }
}

u64 Hart::pending_interrupts() const noexcept {
    u64 pending = mip & interrupt::ssi;
    pending |= field_if(msip.load(std::memory_order_relaxed), interrupt::msi);
    pending |= field_if(timer_pending(mtimecmp), interrupt::mti);
    pending |= field_if(meip.load(std::memory_order_relaxed), interrupt::mei);
    // Sstc: with menvcfg.STCE the supervisor timer interrupt comes from
    // stimecmp; without it M-mode software sets the bit.
    pending |= (menvcfg & envcfg::stce) != 0 ? field_if(timer_pending(stimecmp), interrupt::sti)
                                             : mip & interrupt::sti;
    pending |= mip & interrupt::sei;
    pending |= field_if(seip.load(std::memory_order_relaxed), interrupt::sei);
    return pending;
}

u64 Hart::deliverable_interrupts() const noexcept {
    const u64 ready = pending_interrupts() & mie;
    if (ready == 0) {
        return 0;
    }
    const bool machine_enabled = privilege != privilege::machine || (mstatus & mstatus::mie) != 0;
    const bool supervisor_enabled =
        privilege == privilege::user ||
        (privilege == privilege::supervisor && (mstatus & mstatus::sie) != 0);
    return field_if(machine_enabled, ready & ~mideleg) |
           field_if(supervisor_enabled, ready & mideleg);
}

void Hart::take_interrupt(u64 ready) noexcept {
    // Interrupts for M-mode come before those delegated to S-mode, and
    // within each, external before software before timer.
    const u64 for_machine = ready & ~mideleg;
    const u64 candidates = for_machine != 0 ? for_machine : ready;
    static constexpr unsigned order[] = {
        interrupt::machine_external,    interrupt::machine_software,    interrupt::machine_timer,
        interrupt::supervisor_external, interrupt::supervisor_software, interrupt::supervisor_timer,
    };
    for (const unsigned number : order) {
        if (((candidates >> number) & 1) != 0) {
            take_trap(cause::interrupt_flag | number, 0);
            return;
        }
    }
}

void Hart::take_trap(u64 cause, u64 tval) noexcept {
    const bool is_interrupt = (cause & cause::interrupt_flag) != 0;
    const u64 code = cause & ~cause::interrupt_flag;
    const u64 delegation = is_interrupt ? mideleg : medeleg;
    const bool delegated =
        privilege != privilege::machine && code < 64 && ((delegation >> code) & 1) != 0;

    // The previous interrupt enable, privilege mode and expected-landing-pad
    // state are saved, and interrupts and the expectation are cleared.
    u64 status = mstatus;
    u64 vector = 0;
    if (delegated) {
        sepc = pc;
        scause = cause;
        stval = tval;
        status &= ~(mstatus::spie | mstatus::spp | mstatus::spelp);
        status |= field_if((status & mstatus::sie) != 0, mstatus::spie);
        status |= field_if(privilege == privilege::supervisor, mstatus::spp);
        status |= field_if(landing_pad_expected, mstatus::spelp);
        status &= ~mstatus::sie;
        vector = stvec;
    } else {
        mepc = pc;
        mcause = cause;
        mtval = tval;
        status &= ~(mstatus::mpie | mstatus::mpp | mstatus::mpelp);
        status |= field_if((status & mstatus::mie) != 0, mstatus::mpie);
        status |= u64{privilege} << mstatus::mpp_shift;
        status |= field_if(landing_pad_expected, mstatus::mpelp);
        status &= ~mstatus::mie;
        vector = mtvec;
    }
    mstatus = status;
    set_privilege(delegated ? privilege::supervisor : privilege::machine);
    landing_pad_expected = false;
    reservation_valid = false; // BEH-ATOM-003

    const u64 base = vector & ~u64{3};
    pc = (vector & 1) != 0 && is_interrupt ? base + 4 * code : base;

    ++clock;
    ++unretired;
}

bool Hart::check_landing_pad() {
    u32 instruction = 0;
    if (!fetch_slow(pc, instruction)) {
        take_trap(fault_cause_, fault_address_);
        return false;
    }
    // A landing pad is `auipc x0, label` at a four-byte-aligned address. A
    // non-zero label must match bits 31:12 of x7.
    const bool is_landing_pad = (instruction & 0xfff) == 0x017 && (pc & 3) == 0;
    const u32 label = instruction >> 12;
    const bool label_matches = label == 0 || label == ((x[7] >> 12) & 0xfffff);
    if (!is_landing_pad || !label_matches) {
        take_trap(cause::software_check, landing_pad_fault);
        return false;
    }
    landing_pad_expected = false;
    return true;
}

// --- Floating-point environment ---------------------------------------------

void Hart::apply_rounding_mode() noexcept {
    if (host_fp_active_) {
        std::fesetround(fp::host_rounding(frm));
    }
}

void Hart::enter_host_fp() noexcept {
    std::fegetenv(&saved_fp_environment_);
    std::fesetenv(FE_DFL_ENV);
    host_fp_active_ = true;
    apply_rounding_mode();
}

void Hart::leave_host_fp() noexcept {
    fflags |= fp::take_host_flags();
    host_fp_active_ = false;
    std::fesetenv(&saved_fp_environment_);
}

// --- CSRs -------------------------------------------------------------------

bool Hart::csr_permitted(u32 address) const noexcept {
    if (privilege < ((address >> 8) & 3)) {
        return false;
    }
    if (privilege == privilege::machine) {
        return true;
    }
    if (in_range(address, csr::cycle, csr::hpmcounter31)) {
        const u64 bit = u64{1} << (address & 31);
        return (mcounteren & bit) != 0 &&
               (privilege == privilege::supervisor || (scounteren & bit) != 0);
    }
    if (address == csr::satp) {
        return (mstatus & mstatus::tvm) == 0;
    }
    if (address == csr::stimecmp) {
        return (menvcfg & envcfg::stce) != 0 && (mcounteren & time_enable) != 0;
    }
    return true;
}

bool Hart::csr_read(u32 address, u64& value) {
    const u64 sd = field_if((mstatus & mstatus::fs) == mstatus::fs, mstatus::sd);
    switch (address) {
    case csr::fflags:
    case csr::frm:
    case csr::fcsr:
        if (!fp_enabled()) {
            return false;
        }
        if (host_fp_active_) {
            fflags |= fp::take_host_flags();
        }
        value = address == csr::fflags ? fflags
                : address == csr::frm  ? frm
                                       : (static_cast<u64>(frm) << 5) | fflags;
        return true;
    case csr::cycle:
    case csr::mcycle:
        value = retired() + mcycle_offset;
        return true;
    case csr::instret:
    case csr::minstret:
        value = retired() + minstret_offset;
        return true;
    case csr::time:
        value = mtime();
        return true;
    case csr::mstatus:
        value = mstatus | (xl_64 << 32) | (xl_64 << 34) | sd;
        return true;
    case csr::sstatus:
        value = (mstatus & mstatus::sstatus_mask) | (xl_64 << 32) | sd;
        return true;
    case csr::misa:
        value = misa_value;
        return true;
    case csr::medeleg:
        value = medeleg;
        return true;
    case csr::mideleg:
        value = mideleg;
        return true;
    case csr::mie:
        value = mie;
        return true;
    case csr::sie:
        value = mie & mideleg;
        return true;
    case csr::mtvec:
        value = mtvec;
        return true;
    case csr::stvec:
        value = stvec;
        return true;
    case csr::mcounteren:
        value = mcounteren;
        return true;
    case csr::scounteren:
        value = scounteren;
        return true;
    case csr::menvcfg:
        value = menvcfg;
        return true;
    case csr::senvcfg:
        value = senvcfg;
        return true;
    case csr::mscratch:
        value = mscratch;
        return true;
    case csr::sscratch:
        value = sscratch;
        return true;
    case csr::mepc:
        value = mepc;
        return true;
    case csr::sepc:
        value = sepc;
        return true;
    case csr::mcause:
        value = mcause;
        return true;
    case csr::scause:
        value = scause;
        return true;
    case csr::mtval:
        value = mtval;
        return true;
    case csr::stval:
        value = stval;
        return true;
    case csr::mip:
        value = pending_interrupts();
        return true;
    case csr::sip:
        value = pending_interrupts() & mideleg;
        return true;
    case csr::satp:
        value = satp;
        return true;
    case csr::stimecmp:
        value = stimecmp;
        return true;
    case csr::mseccfg:
        value = mseccfg;
        return true;
    case csr::mhartid:
        value = id_;
        return true;
    // There are no debug triggers (BEH-ARCH-006): trigger 0 is selected and
    // reports that it does not exist.
    case csr::tselect:
    case csr::tdata1:
    case csr::tdata2:
    case csr::tdata3:
    case csr::mcountinhibit:
    case csr::mvendorid:
    case csr::marchid:
    case csr::mimpid:
    case csr::mconfigptr:
        value = 0;
        return true;
    default:
        break;
    }
    if (is_hpm(address)) {
        value = 0;
        return true;
    }
    // PMP: 16 entries are implemented. The registers of the other 48 exist
    // and are zero. Each even pmpcfg register holds eight entries.
    if (in_range(address, csr::pmpaddr0, pmpaddr63)) {
        const u32 index = address - csr::pmpaddr0;
        value = index < pmp::entries ? pmpaddr[index] : 0;
        return true;
    }
    if (in_range(address, csr::pmpcfg0, pmpcfg14) && (address & 1) == 0) {
        const u32 first = (address - csr::pmpcfg0) * 4;
        value = first < pmp::entries ? load_le<u64>(&pmpcfg[first]) : 0;
        return true;
    }
    return false;
}

bool Hart::csr_write(u32 address, u64 value, bool retiring) {
    if ((address >> 10) == 3) {
        return false; // the read-only quarter of the CSR space
    }
    switch (address) {
    case csr::fflags:
    case csr::frm:
    case csr::fcsr:
        if (!fp_enabled()) {
            return false;
        }
        if (address != csr::frm) {
            if (host_fp_active_) {
                std::feclearexcept(FE_ALL_EXCEPT);
            }
            fflags = static_cast<u32>(value & 0x1f);
        }
        if (address != csr::fflags) {
            frm = static_cast<u32>((address == csr::frm ? value : value >> 5) & 7);
            apply_rounding_mode();
        }
        set_fp_dirty();
        refresh_jit_context();
        return true;
    case csr::mcycle:
        mcycle_offset = value - retired() - (retiring ? 1 : 0);
        return true;
    case csr::minstret:
        minstret_offset = value - retired() - (retiring ? 1 : 0);
        return true;
    case csr::mstatus: {
        u64 updated = (mstatus & ~mstatus_writable) | (value & mstatus_writable);
        // There is no privilege mode 2: asking for it gives U-mode.
        if ((updated & mstatus::mpp) == (u64{2} << mstatus::mpp_shift)) {
            updated &= ~mstatus::mpp;
        }
        write_mstatus(updated);
        return true;
    }
    case csr::sstatus:
        write_mstatus((mstatus & ~mstatus::sstatus_mask) | (value & mstatus::sstatus_mask));
        return true;
    case csr::medeleg:
        medeleg = value & medeleg_writable;
        return true;
    case csr::mideleg:
        mideleg = value & interrupt::supervisor;
        end_burst();
        return true;
    case csr::mie:
        mie = value & mie_writable;
        end_burst();
        return true;
    case csr::sie:
        mie = (mie & ~mideleg) | (value & mideleg);
        end_burst();
        return true;
    case csr::mip: {
        // With Sstc enabled the supervisor timer bit is not software's.
        const u64 writable = interrupt::ssi | interrupt::sei |
                             field_if((menvcfg & envcfg::stce) == 0, interrupt::sti);
        mip = (mip & ~writable) | (value & writable);
        end_burst();
        return true;
    }
    case csr::sip: {
        const u64 writable = interrupt::ssi & mideleg;
        mip = (mip & ~writable) | (value & writable);
        end_burst();
        return true;
    }
    case csr::mtvec:
        mtvec = value & ~u64{2}; // modes 2 and 3 are reserved
        return true;
    case csr::stvec:
        stvec = value & ~u64{2};
        return true;
    case csr::mcounteren:
        mcounteren = value & counteren_writable;
        return true;
    case csr::scounteren:
        scounteren = value & counteren_writable;
        return true;
    case csr::menvcfg:
        menvcfg = legal_envcfg(value) & menvcfg_writable;
        end_burst(); // STCE decides where the supervisor timer interrupt comes from
        refresh_jit_context();
        return true;
    case csr::senvcfg:
        senvcfg = legal_envcfg(value) & senvcfg_writable;
        refresh_jit_context();
        return true;
    case csr::mscratch:
        mscratch = value;
        return true;
    case csr::sscratch:
        sscratch = value;
        return true;
    case csr::mepc:
        mepc = value & ~u64{1};
        return true;
    case csr::sepc:
        sepc = value & ~u64{1};
        return true;
    case csr::mcause:
        mcause = value;
        return true;
    case csr::scause:
        scause = value;
        return true;
    case csr::mtval:
        mtval = value;
        return true;
    case csr::stval:
        stval = value;
        return true;
    case csr::satp: {
        // A write that asks for a mode other than Bare or Sv39 has no effect.
        const u64 mode = value >> satp::mode_shift;
        if (mode != satp::mode_bare && mode != satp::mode_sv39) {
            return true;
        }
        const u64 updated = (mode << satp::mode_shift) | (value & satp::ppn);
        if (updated != satp) {
            satp = updated;
            flush_tlb();
        }
        return true;
    }
    case csr::stimecmp:
        stimecmp = value;
        end_burst(); // the timer deadline moved
        return true;
    case csr::mseccfg:
        mseccfg = value & mseccfg_mlpe;
        refresh_jit_context();
        return true;
    case csr::misa:
    case csr::mcountinhibit:
    case csr::tselect:
    case csr::tdata1:
    case csr::tdata2:
    case csr::tdata3:
        return true; // no writable fields
    default:
        break;
    }
    if (is_hpm(address)) {
        return true;
    }
    if (in_range(address, csr::pmpaddr0, pmpaddr63)) {
        const u32 index = address - csr::pmpaddr0;
        if (index >= pmp::entries) {
            return true;
        }
        // A locked entry cannot be changed, and nor can the entry below a
        // locked top-of-range entry, which is that range's base.
        const bool locked = (pmpcfg[index] & pmp::lock) != 0;
        const bool base_of_locked =
            index + 1 < pmp::entries &&
            (pmpcfg[index + 1] & (pmp::lock | pmp::a)) == (pmp::lock | pmp::a_tor);
        if (!locked && !base_of_locked) {
            pmpaddr[index] = value & pmpaddr_writable;
            context_changed();
        }
        return true;
    }
    if (in_range(address, csr::pmpcfg0, pmpcfg14) && (address & 1) == 0) {
        const u32 first = (address - csr::pmpcfg0) * 4;
        for (u32 index = first; index < first + 8 && index < pmp::entries; ++index) {
            if ((pmpcfg[index] & pmp::lock) != 0) {
                continue;
            }
            u8 config = static_cast<u8>(value >> (8 * (index - first))) &
                        (pmp::r | pmp::w | pmp::x | pmp::a | pmp::lock);
            if ((config & pmp::r) == 0) {
                config &= static_cast<u8>(~pmp::w); // write without read is reserved
            }
            pmpcfg[index] = config;
        }
        context_changed();
        return true;
    }
    return false;
}

// --- Snapshots ----------------------------------------------------------------

void Hart::save(SnapshotWriter& out) const {
    out.word(id_);
    for (const u64 value : x) {
        out.quad(value);
    }
    for (const u64 value : f) {
        out.quad(value);
    }
    out.quad(pc);
    out.quad(clock);
    out.quad(unretired);
    out.word(privilege);
    for (const u64 value :
         {mstatus,       mtvec,   mscratch, mepc,       mcause,  mtval,   mie,
          mip,           medeleg, mideleg,  mcounteren, menvcfg, mseccfg, minstret_offset,
          mcycle_offset, stvec,   sscratch, sepc,       scause,  stval,   scounteren,
          senvcfg,       satp,    stimecmp}) {
        out.quad(value);
    }
    for (const u64 value : pmpaddr) {
        out.quad(value);
    }
    out.bytes(pmpcfg);
    out.quad(mtime_offset.load(std::memory_order_relaxed));
    out.quad(mtimecmp.load(std::memory_order_relaxed));
    out.flag(msip.load(std::memory_order_relaxed));
    out.word(fflags);
    out.word(frm);
    out.flag(landing_pad_expected);
    out.flag(waiting);
    out.word(hsm_state.load(std::memory_order_relaxed));
    out.quad(start_pc);
    out.quad(start_opaque);
    out.flag(reservation_valid);
    out.word(reservation_size);
    out.quad(reservation_address);
    out.quad(reservation_value);

    // The TLBs: for each, the entries that hold a page, each as where it is
    // in the TLB, what it may be used for, and the page's virtual and
    // physical addresses. A host address means nothing to another machine.
    const auto physical_of = [this](u64 tag, u64 addend) {
        return bus_.address_of(host_address(tag + addend));
    };
    for (const auto& mode : tlb) {
        u32 count = 0;
        for (const TlbEntry& entry : mode) {
            count += entry.read_tag != no_page || entry.write_tag != no_page ||
                             entry.guarded_tag != no_page
                         ? 1
                         : 0;
        }
        out.word(count);
        for (u32 index = 0; index < tlb_entries; ++index) {
            const TlbEntry& entry = mode[index];
            const bool writable = entry.write_tag != no_page || entry.guarded_tag != no_page;
            const u64 page = entry.read_tag != no_page    ? entry.read_tag
                             : entry.write_tag != no_page ? entry.write_tag
                                                          : entry.guarded_tag;
            if (page == no_page) {
                continue;
            }
            out.word(index);
            out.byte(static_cast<u8>((entry.read_tag != no_page ? 1 : 0) | (writable ? 2 : 0)));
            out.quad(page);
            out.quad(physical_of(page, entry.addend));
        }
    }
    for (const auto& mode : fetch_tlb) {
        u32 count = 0;
        for (const FetchTlbEntry& entry : mode) {
            count += entry.tag != no_page ? 1 : 0;
        }
        out.word(count);
        for (u32 index = 0; index < tlb_entries; ++index) {
            const FetchTlbEntry& entry = mode[index];
            if (entry.tag == no_page) {
                continue;
            }
            out.word(index);
            out.quad(entry.tag);
            out.quad(physical_of(entry.tag, entry.addend));
        }
    }
}

void Hart::load(SnapshotReader& in) {
    using snapshot::require;
    require(in.word() == id_, "a hart is out of place");
    for (u64& value : x) {
        value = in.quad();
    }
    require(x[0] == 0, "x0 is not zero");
    for (u64& value : f) {
        value = in.quad();
    }
    pc = in.quad();
    clock = in.quad();
    unretired = in.quad();
    privilege = in.word();
    require((pc & 1) == 0 && unretired <= clock, "a hart's program counter or clock is not one");
    require(privilege == privilege::user || privilege == privilege::supervisor ||
                privilege == privilege::machine,
            "a hart is in no privilege mode");

    // The CSRs, each of which must hold what a write of it could have left.
    for (u64* const value :
         {&mstatus,       &mtvec,   &mscratch, &mepc,       &mcause,  &mtval,   &mie,
          &mip,           &medeleg, &mideleg,  &mcounteren, &menvcfg, &mseccfg, &minstret_offset,
          &mcycle_offset, &stvec,   &sscratch, &sepc,       &scause,  &stval,   &scounteren,
          &senvcfg,       &satp,    &stimecmp}) {
        *value = in.quad();
    }
    const u64 satp_mode = satp >> satp::mode_shift;
    const bool legal =
        (mstatus & ~mstatus_writable) == 0 &&
        (mstatus & mstatus::mpp) != (u64{2} << mstatus::mpp_shift) && (mtvec & 2) == 0 &&
        (stvec & 2) == 0 && (mepc & 1) == 0 && (sepc & 1) == 0 && (mie & ~mie_writable) == 0 &&
        (mip & ~interrupt::supervisor) == 0 && (medeleg & ~medeleg_writable) == 0 &&
        (mideleg & ~interrupt::supervisor) == 0 && (mcounteren & ~counteren_writable) == 0 &&
        (scounteren & ~counteren_writable) == 0 &&
        (legal_envcfg(menvcfg) & menvcfg_writable) == menvcfg &&
        (legal_envcfg(senvcfg) & senvcfg_writable) == senvcfg && (mseccfg & ~mseccfg_mlpe) == 0 &&
        (satp_mode == satp::mode_bare || satp_mode == satp::mode_sv39) &&
        ((satp_mode << satp::mode_shift) | (satp & satp::ppn)) == satp;
    require(legal, "a CSR holds what it cannot");
    for (u64& value : pmpaddr) {
        value = in.quad();
        require((value & ~pmpaddr_writable) == 0, "a PMP address holds what it cannot");
    }
    const std::span<const u8> configurations = in.bytes(pmp::entries);
    for (unsigned index = 0; index < pmp::entries; ++index) {
        const u8 config = configurations[index];
        require((config & ~(pmp::r | pmp::w | pmp::x | pmp::a | pmp::lock)) == 0 &&
                    ((config & pmp::w) == 0 || (config & pmp::r) != 0),
                "a PMP configuration holds what it cannot");
        pmpcfg[index] = config;
    }
    mtime_offset.store(in.quad(), std::memory_order_relaxed);
    mtimecmp.store(in.quad(), std::memory_order_relaxed);
    msip.store(in.flag(), std::memory_order_relaxed);
    fflags = in.word();
    frm = in.word();
    require(fflags <= 0x1f && frm <= 7, "the floating-point CSRs hold what they cannot");
    landing_pad_expected = in.flag();
    waiting = in.flag();
    const u32 state = in.word();
    // Never pending: a start asked for in a slice is done by its end.
    require(state == hsm::started || state == hsm::stopped || state == hsm::suspended,
            "a hart is in no state");
    hsm_state.store(state, std::memory_order_relaxed);
    start_pc = in.quad();
    start_opaque = in.quad();
    reservation_valid = in.flag();
    reservation_size = in.word();
    require(reservation_size == 0 || reservation_size == 4 || reservation_size == 8,
            "a reservation is of no size");
    reservation_address = in.quad();
    reservation_value = in.quad();

    // What is derived from those, and then the TLBs, which that empties.
    context_changed();
    const auto host_addend = [this](u32 index, u64 page, u64 physical) {
        require(index < tlb_entries && (page & (platform::page_size - 1)) == 0 &&
                    (page >> platform::page_shift) % tlb_entries == index &&
                    (physical & (platform::page_size - 1)) == 0,
                "a TLB entry is not one");
        // Where the page is checked against the memory map (IMP-MEM-003).
        const u8* const host_page = bus_.ram(physical, platform::page_size);
        require(host_page != nullptr, "a TLB entry is of no page of RAM");
        return static_cast<u64>(reinterpret_cast<std::uintptr_t>(host_page)) - page;
    };
    for (auto& mode : tlb) {
        const u32 count = in.word();
        require(count <= tlb_entries, "a TLB has too many entries");
        for (u32 entry_number = 0; entry_number < count; ++entry_number) {
            const u32 index = in.word();
            const u8 allowed = in.byte();
            const u64 page = in.quad();
            const u64 physical = in.quad();
            require(allowed >= 1 && allowed <= 3, "a TLB entry allows nothing");
            const u64 addend = host_addend(index, page, physical);
            // Stores to it are noticed if anything wants them to be.
            const bool guarded =
                store_logging_ || (jit_ != nullptr && jit_->is_protected(physical));
            const bool writable = (allowed & 2) != 0;
            mode[index] =
                TlbEntry{(allowed & 1) != 0 ? page : no_page, writable && !guarded ? page : no_page,
                         addend, writable && guarded ? page : no_page};
        }
    }
    for (auto& mode : fetch_tlb) {
        const u32 count = in.word();
        require(count <= tlb_entries, "a TLB has too many entries");
        for (u32 entry_number = 0; entry_number < count; ++entry_number) {
            const u32 index = in.word();
            const u64 page = in.quad();
            const u64 physical = in.quad();
            mode[index % tlb_entries] = FetchTlbEntry{page, host_addend(index, page, physical)};
        }
    }
    // Nothing of another hart's, or of the frontend's, came with it.
    forget_compiled();
    fence_targets_ = 0;
    logged_stores_.clear();
}

} // namespace mym
