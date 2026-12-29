#include "core/hart.hpp"

#include <algorithm>
#include <limits>

#include "core/fp.hpp"

namespace mym {

namespace {

// misa: 64-bit, with A, B, C, D, F, I and M.
constexpr u64 misa_value = (u64{2} << 62) | (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) |
                           (1u << 5) | (1u << 8) | (1u << 12);

constexpr u64 mstatus_writable = mstatus::mie | mstatus::mpie | mstatus::fs | mstatus::mpelp;
constexpr u64 mie_writable = interrupt::msi | interrupt::mti | interrupt::mei;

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

} // namespace

Hart::Hart(u32 id, Bus& bus, u32 instructions_per_tick)
    : id_(id), instructions_per_tick_(instructions_per_tick), bus_(bus) {
    flush_tlb();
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

    mstatus = 0;
    mtvec = 0;
    mscratch = 0;
    mepc = 0;
    mcause = 0;
    mtval = 0;
    mie = 0;
    mseccfg = 0;
    minstret_offset = 0;
    mcycle_offset = 0;
    mtime_offset = 0;
    mtimecmp = 0;
    msip = false;
    meip = false;
    fflags = 0;
    frm = 0;
    landing_pad_expected = false;
    waiting = false;
    reservation_valid = false;
    flush_tlb();
}

void Hart::flush_tlb() noexcept {
    for (TlbEntry& entry : tlb) {
        entry = TlbEntry{no_page, no_page, no_page, nullptr};
    }
}

// --- Time and interrupts ----------------------------------------------------

u64 Hart::timer_deadline() const noexcept {
    const u64 per_tick = instructions_per_tick_;
    const u64 never = std::numeric_limits<u64>::max();
    const u64 now = mtime();
    if (now >= mtimecmp) {
        return 0;
    }
    // The clock value at the start of the tick in which mtime reaches mtimecmp.
    const u64 tick = clock / per_tick;
    const u64 remaining = mtimecmp - now;
    return remaining > never / per_tick - tick ? never : (tick + remaining) * per_tick;
}

void Hart::skip_to(u64 clock_value) noexcept {
    if (clock_value > clock) {
        unretired += clock_value - clock;
        clock = clock_value;
    }
}

u64 Hart::pending_interrupts() const noexcept {
    u64 pending = 0;
    pending |= msip ? interrupt::msi : 0;
    pending |= clock >= timer_deadline() ? interrupt::mti : 0;
    pending |= meip ? interrupt::mei : 0;
    return pending;
}

void Hart::take_interrupt(u64 ready) noexcept {
    // Priority order: external, software, timer.
    unsigned number = interrupt::machine_timer;
    if ((ready & interrupt::mei) != 0) {
        number = interrupt::machine_external;
    } else if ((ready & interrupt::msi) != 0) {
        number = interrupt::machine_software;
    }
    take_trap(cause::interrupt_flag | number, 0);
}

void Hart::take_trap(u64 cause, u64 tval) noexcept {
    mepc = pc;
    mcause = cause;
    mtval = tval;

    // Previous interrupt enable and expected-landing-pad state are saved, and
    // both are then cleared. MPP is hardwired to M.
    u64 status = mstatus & ~(mstatus::mpie | mstatus::mpelp);
    status |= (status & mstatus::mie) != 0 ? mstatus::mpie : 0;
    status |= landing_pad_expected ? mstatus::mpelp : 0;
    status &= ~mstatus::mie;
    mstatus = status;
    landing_pad_expected = false;
    reservation_valid = false; // BEH-ATOM-003

    const u64 base = mtvec & ~u64{3};
    const bool vectored = (mtvec & 1) != 0 && (cause & cause::interrupt_flag) != 0;
    pc = vectored ? base + 4 * (cause & ~cause::interrupt_flag) : base;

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

// --- Memory slow paths ------------------------------------------------------

bool Hart::tlb_fill(u64 address) {
    const u64 page = address & ~(platform::page_size - 1);
    u8* const host_page = bus_.ram(page, platform::page_size);
    if (host_page == nullptr) {
        return false;
    }
    const u64 page_number = address >> platform::page_shift;
    TlbEntry& entry = tlb[page_number % tlb_entries];
    entry.read_tag = page_number;
    entry.write_tag = page_number;
    entry.execute_tag = page_number;
    entry.page = host_page;
    return true;
}

bool Hart::fetch_slow(u64 address, u32& instruction) {
    // Only RAM is executable.
    const u8* const low = bus_.ram(address, 2);
    if (low == nullptr) {
        fault_cause_ = cause::fetch_access;
        fault_address_ = address;
        return false;
    }
    u32 bits = load_le<u16>(low);
    if ((bits & 3) == 3) {
        const u8* const high = bus_.ram(address + 2, 2);
        if (high == nullptr) {
            fault_cause_ = cause::fetch_access;
            fault_address_ = address + 2;
            return false;
        }
        bits |= static_cast<u32>(load_le<u16>(high)) << 16;
    }
    tlb_fill(address);
    instruction = bits;
    return true;
}

bool Hart::load_slow(u64 address, unsigned size, u64& value) {
    if (!bus_.read(*this, address, size, value)) {
        fault_cause_ = cause::load_access;
        fault_address_ = address;
        return false;
    }
    tlb_fill(address);
    return true;
}

bool Hart::store_slow(u64 address, unsigned size, u64 value) {
    if (!bus_.write(*this, address, size, value)) {
        fault_cause_ = cause::store_access;
        fault_address_ = address;
        return false;
    }
    tlb_fill(address);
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

bool Hart::begin_rounding(unsigned rm) noexcept {
    const unsigned effective = rm == fp::rounding::dynamic ? frm : rm;
    if (effective > fp::rounding::nearest_max_magnitude) {
        return false;
    }
    if (effective != frm) {
        std::fesetround(fp::host_rounding(effective));
        rounding_switched_ = true;
    }
    return true;
}

void Hart::end_rounding() noexcept {
    if (rounding_switched_) {
        rounding_switched_ = false;
        std::fesetround(fp::host_rounding(frm));
    }
}

// --- CSRs -------------------------------------------------------------------

bool Hart::csr_read(u32 address, u64& value) {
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
        // MPP is hardwired to M, and SD summarises FS.
        value = mstatus | mstatus::mpp | ((mstatus & mstatus::fs) == mstatus::fs ? mstatus::sd : 0);
        return true;
    case csr::misa:
        value = misa_value;
        return true;
    case csr::mie:
        value = mie;
        return true;
    case csr::mtvec:
        value = mtvec;
        return true;
    case csr::mscratch:
        value = mscratch;
        return true;
    case csr::mepc:
        value = mepc;
        return true;
    case csr::mcause:
        value = mcause;
        return true;
    case csr::mtval:
        value = mtval;
        return true;
    case csr::mip:
        value = pending_interrupts();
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
        if (is_hpm(address)) {
            value = 0;
            return true;
        }
        return false;
    }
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
        return true;
    case csr::mcycle:
        mcycle_offset = value - retired() - (retiring ? 1 : 0);
        return true;
    case csr::minstret:
        minstret_offset = value - retired() - (retiring ? 1 : 0);
        return true;
    case csr::mstatus:
        mstatus = value & mstatus_writable;
        end_burst(); // an interrupt may have become deliverable
        return true;
    case csr::mie:
        mie = value & mie_writable;
        end_burst();
        return true;
    case csr::mtvec:
        mtvec = value & ~u64{2}; // modes 2 and 3 are reserved
        return true;
    case csr::mscratch:
        mscratch = value;
        return true;
    case csr::mepc:
        mepc = value & ~u64{1};
        return true;
    case csr::mcause:
        mcause = value;
        return true;
    case csr::mtval:
        mtval = value;
        return true;
    case csr::mseccfg:
        mseccfg = value & mseccfg_mlpe;
        return true;
    case csr::misa:
    case csr::mip:
    case csr::mcountinhibit:
    case csr::tselect:
    case csr::tdata1:
    case csr::tdata2:
    case csr::tdata3:
        return true; // no writable fields
    default:
        return is_hpm(address);
    }
}

} // namespace mym
