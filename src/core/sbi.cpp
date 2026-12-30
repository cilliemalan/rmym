#include "core/sbi.hpp"

#include <algorithm>

#include "core/bus.hpp"
#include "core/devices/power.hpp"
#include "core/devices/uart.hpp"
#include "core/hart.hpp"
#include "core/version.hpp"

namespace mym {

namespace {

// Extension identifiers, in a7.
constexpr u64 extension_base = 0x10;
constexpr u64 extension_timer = 0x5449'4d45;   // "TIME"
constexpr u64 extension_reset = 0x5352'5354;   // "SRST"
constexpr u64 extension_console = 0x4442'434e; // "DBCN"
constexpr u64 extension_ipi = 0x73'5049;       // "sPI"
constexpr u64 extension_fence = 0x5246'4e43;   // "RFNC"
constexpr u64 extension_hart = 0x48'534d;      // "HSM"

// Errors, in a0.
constexpr u64 success = 0;
constexpr u64 not_supported = static_cast<u64>(i64{-2});
constexpr u64 invalid_parameter = static_cast<u64>(i64{-3});
constexpr u64 invalid_address = static_cast<u64>(i64{-5});
constexpr u64 already_available = static_cast<u64>(i64{-6});

/// Version 2.0: the major version above bit 24, the minor below.
constexpr u64 specification_version = u64{2} << 24;
/// "mym". Not in the specification's registry of implementations (ADR-0008).
constexpr u64 implementation_id = 0x6d'796d;

// Functions of the base extension.
constexpr u64 base_specification_version = 0;
constexpr u64 base_implementation_id = 1;
constexpr u64 base_implementation_version = 2;
constexpr u64 base_probe_extension = 3;
constexpr u64 base_mvendorid = 4;
constexpr u64 base_marchid = 5;
constexpr u64 base_mimpid = 6;

constexpr u64 timer_set = 0;

constexpr u64 reset_system = 0;
constexpr u64 reset_type_shutdown = 0;
constexpr u64 reset_type_cold_reboot = 1;
constexpr u64 reset_type_warm_reboot = 2;
constexpr u64 reset_reason_none = 0;
constexpr u64 reset_reason_failure = 1;

constexpr u64 console_write = 0;
constexpr u64 console_read = 1;
constexpr u64 console_write_byte = 2;

/// The most bytes one console call moves. The specification lets a call move
/// fewer than it was asked to, and this keeps one instruction from costing
/// the host more than a page of work (BEH-SEC-002).
constexpr u64 console_chunk = platform::page_size;

constexpr u64 ipi_send = 0;

constexpr u64 fence_instructions = 0;
constexpr u64 fence_translations = 1;
constexpr u64 fence_translations_of_space = 2;

constexpr u64 hart_start = 0;
constexpr u64 hart_stop = 1;
constexpr u64 hart_status = 2;
constexpr u64 hart_suspend = 3;
/// The suspend types that exist without a platform defining more: one that
/// keeps the hart's state, and one that does not.
constexpr u64 suspend_retentive = 0;
constexpr u64 suspend_non_retentive = 0x8000'0000u;

/// A hart mask base that means every hart.
constexpr u64 every_hart = ~u64{0};

constexpr bool is_implemented(u64 extension) noexcept {
    return extension == extension_base || extension == extension_timer ||
           extension == extension_reset || extension == extension_console ||
           extension == extension_ipi || extension == extension_fence ||
           extension == extension_hart;
}

// Registers, by number.
constexpr unsigned a0 = 10;
constexpr unsigned a1 = 11;
constexpr unsigned a2 = 12;
constexpr unsigned a6 = 16;
constexpr unsigned a7 = 17;

} // namespace

void Sbi::start(Hart& hart) const {
    // What OpenSBI leaves a kernel with on this machine, written as firmware
    // would write it, so that each value is legalised as the guest's would
    // be. Two things differ. Every exception that can be delegated is, where
    // firmware keeps some to pass on itself: there is no M-mode here to pass
    // them on. And one PMP entry opens all of memory, where firmware first
    // fences itself off: there is nothing of it in memory.
    hart.csr_write(csr::mstatus, mstatus::fs | mstatus::mpie, false);
    hart.csr_write(csr::medeleg, ~(u64{1} << cause::supervisor_ecall), false);
    hart.csr_write(csr::mideleg, interrupt::supervisor, false);
    hart.csr_write(csr::mcounteren, ~u64{0}, false);
    hart.csr_write(csr::scounteren, u64{1} << (csr::time - csr::cycle), false);
    hart.csr_write(csr::menvcfg, envcfg::stce | envcfg::cbze | envcfg::cbcfe | envcfg::cbie, false);
    hart.csr_write(csr::pmpaddr0, ~u64{0}, false);
    hart.csr_write(csr::pmpcfg0, pmp::a_napot | pmp::r | pmp::w | pmp::x, false);
    hart.csr_write(csr::stvec, hart.pc, false);
    // No machine timer interrupt is ever pending: nothing could take it.
    hart.mtimecmp = ~u64{0};
    hart.privilege = privilege::supervisor;
    hart.context_changed();
    // One hart enters the kernel, which starts the others when it is ready
    // for them (BEH-BOOT-008).
    hart.hsm_state.store(hart.id() == 0 ? hsm::started : hsm::stopped, std::memory_order_seq_cst);
}

void Sbi::call(Hart& hart) {
    const u64 function = hart.x[a6];
    Result result{not_supported, 0};
    switch (hart.x[a7]) {
    case extension_base:
        result = base(hart, function);
        break;
    case extension_timer:
        result = timer(hart, function);
        break;
    case extension_reset:
        result = system_reset(hart, function);
        break;
    case extension_console:
        result = console(hart, function);
        break;
    case extension_ipi:
        result = ipi(hart, function);
        break;
    case extension_fence:
        result = remote_fence(hart, function);
        break;
    case extension_hart:
        result = hart_state(hart, function);
        break;
    default:
        break; // BEH-SBI-003
    }
    hart.x[a0] = result.error;
    hart.x[a1] = result.value;
}

// BEH-SBI-002.
Sbi::Result Sbi::base(Hart& hart, u64 function) {
    u64 value = 0;
    switch (function) {
    case base_specification_version:
        return {success, specification_version};
    case base_implementation_id:
        return {success, implementation_id};
    case base_implementation_version:
        return {success, version_number()};
    case base_probe_extension:
        return {success, is_implemented(hart.x[a0]) ? u64{1} : u64{0}};
    case base_mvendorid:
        hart.csr_read(csr::mvendorid, value);
        return {success, value};
    case base_marchid:
        hart.csr_read(csr::marchid, value);
        return {success, value};
    case base_mimpid:
        hart.csr_read(csr::mimpid, value);
        return {success, value};
    default:
        return {not_supported, 0};
    }
}

// BEH-SBI-004.
Sbi::Result Sbi::timer(Hart& hart, u64 function) {
    if (function != timer_set) {
        return {not_supported, 0};
    }
    // The supervisor timer is Sstc's comparator, which start() switched on:
    // the interrupt is pending exactly while time has reached it, so setting
    // it also clears an interrupt whose time has not come.
    hart.csr_write(csr::stimecmp, hart.x[a0], false);
    return {success, 0};
}

// BEH-SBI-005.
Sbi::Result Sbi::system_reset(Hart& hart, u64 function) {
    if (function != reset_system) {
        return {not_supported, 0};
    }
    // Both arguments are 32 bits wide.
    const u64 type = static_cast<u32>(hart.x[a0]);
    const u64 reason = static_cast<u32>(hart.x[a1]);
    if (reason != reset_reason_none && reason != reset_reason_failure) {
        return {invalid_parameter, 0};
    }
    switch (type) {
    case reset_type_shutdown:
        power_.ask(hart, PowerRequest::power_off, reason == reset_reason_failure ? 1 : 0);
        break;
    case reset_type_cold_reboot:
    case reset_type_warm_reboot:
        power_.ask(hart, PowerRequest::reset);
        break;
    default:
        return {invalid_parameter, 0};
    }
    // The machine acts at the instruction boundary, so the call does return,
    // to a hart that never runs again.
    return {success, 0};
}

/// The host memory of `length` bytes of guest RAM at a physical address
/// given in two registers, or nullptr if they are not all RAM. This is where
/// the guest's address is checked (IMP-MEM-003).
u8* Sbi::guest_bytes(u64 address_low, u64 address_high, u64 length) {
    return address_high != 0 ? nullptr : bus_.ram(address_low, length);
}

// BEH-SBI-006.
Sbi::Result Sbi::console(Hart& hart, u64 function) {
    switch (function) {
    case console_write: {
        const u64 length = std::min(hart.x[a0], console_chunk);
        const u8* const bytes = guest_bytes(hart.x[a1], hart.x[a2], length);
        if (bytes == nullptr) {
            return {invalid_parameter, 0};
        }
        uart_.transmit(bytes, static_cast<std::size_t>(length));
        return {success, length};
    }
    case console_read: {
        const u64 length = std::min(hart.x[a0], console_chunk);
        u8* const bytes = guest_bytes(hart.x[a1], hart.x[a2], length);
        if (bytes == nullptr) {
            return {invalid_parameter, 0};
        }
        // The one place the SBI writes guest memory. Code compiled from it
        // is retired first (IMP-INV-003).
        const RamWrite held = hart.note_write(hart.x[a1], length);
        const std::size_t count = uart_.receive(bytes, static_cast<std::size_t>(length));
        hart.note_stored(hart.x[a1], bytes, count);
        return {success, count};
    }
    case console_write_byte: {
        const u8 byte = static_cast<u8>(hart.x[a0]);
        uart_.transmit(&byte, 1);
        return {success, 0};
    }
    default:
        return {not_supported, 0};
    }
}

/// The harts a call names, a bit for each: bit i of `mask` is hart
/// `base` + i, and a base of all ones is every hart. False if it names a
/// hart the machine does not have.
bool Sbi::named_harts(u64 mask, u64 base, u64& harts) const noexcept {
    const u64 all = hart_count_ >= 64 ? ~u64{0} : (u64{1} << hart_count_) - 1;
    if (base == every_hart) {
        harts = all;
        return true;
    }
    if (base >= hart_count_) {
        return false;
    }
    const u64 named = mask << base;
    if ((named >> base) != mask || (named & ~all) != 0) {
        return false;
    }
    harts = named;
    return true;
}

// BEH-SBI-008.
Sbi::Result Sbi::ipi(Hart& hart, u64 function) {
    if (function != ipi_send) {
        return {not_supported, 0};
    }
    u64 targets = 0;
    if (!named_harts(hart.x[a0], hart.x[a1], targets)) {
        return {invalid_parameter, 0};
    }
    for (u32 index = 0; index < hart_count_; ++index) {
        Hart& target = harts_[index];
        // A hart that is not started takes no interrupts, and is given none
        // to find when it starts.
        if (((targets >> index) & 1) == 0 ||
            target.hsm_state.load(std::memory_order_seq_cst) == hsm::stopped) {
            continue;
        }
        if (&target == &hart) {
            hart.mip |= interrupt::ssi;
            hart.end_burst();
        } else {
            // A hart that waits takes the interrupt at the time it is sent.
            target.post(post::ipi, &hart);
        }
    }
    return {success, 0};
}

// BEH-SBI-009.
Sbi::Result Sbi::remote_fence(Hart& hart, u64 function) {
    if (function != fence_instructions && function != fence_translations &&
        function != fence_translations_of_space) {
        return {not_supported, 0}; // the rest are the hypervisor's
    }
    u64 targets = 0;
    if (!named_harts(hart.x[a0], hart.x[a1], targets)) {
        return {invalid_parameter, 0};
    }
    if (function == fence_instructions) {
        // Nothing to do: no hart keeps anything of an instruction that a
        // store does not retire at once, on every hart (IMP-INV-002).
        return {success, 0};
    }
    // Whatever range and address space are named, everything is forgotten:
    // more than was asked, which a fence allows.
    const u64 self = u64{1} << hart.id();
    if ((targets & self) != 0) {
        hart.flush_tlb();
    }
    if ((targets & ~self) != 0) {
        hart.request_fence(targets & ~self);
    }
    return {success, 0};
}

// BEH-SBI-010.
Sbi::Result Sbi::hart_state(Hart& hart, u64 function) {
    switch (function) {
    case hart_start: {
        const u64 id = hart.x[a0];
        if (id >= hart_count_) {
            return {invalid_parameter, 0};
        }
        if (!bus_.in_ram(hart.x[a1], 2)) {
            return {invalid_address, 0};
        }
        Hart& target = harts_[id];
        u32 expected = hsm::stopped;
        if (!target.hsm_state.compare_exchange_strong(expected, hsm::start_pending,
                                                      std::memory_order_seq_cst)) {
            return {already_available, 0};
        }
        // The target reads these once it sees the start posted, and nobody
        // else writes them while it is pending.
        target.start_pc = hart.x[a1];
        target.start_opaque = hart.x[a2];
        target.post(post::start, &hart); // it starts at the time it is started
        return {success, 0};
    }
    case hart_stop:
        // The hart executes nothing more until another starts it, which
        // gives it a new program counter: the call does not return.
        hart.hsm_state.store(hsm::stopped, std::memory_order_seq_cst);
        hart.end_burst();
        return {success, 0};
    case hart_status: {
        const u64 id = hart.x[a0];
        if (id >= hart_count_) {
            return {invalid_parameter, 0};
        }
        return {success, harts_[id].hsm_state.load(std::memory_order_seq_cst)};
    }
    case hart_suspend: {
        // Both arguments that matter are 32 bits wide.
        const u64 type = static_cast<u32>(hart.x[a0]);
        if (type == suspend_non_retentive) {
            return {not_supported, 0};
        }
        if (type != suspend_retentive) {
            return {invalid_parameter, 0};
        }
        // A suspend that keeps the hart's state is a wait for an interrupt,
        // and the call returns when the wait ends.
        hart.waiting = true;
        hart.hsm_state.store(hsm::suspended, std::memory_order_seq_cst);
        hart.end_burst();
        return {success, 0};
    }
    default:
        return {not_supported, 0};
    }
}

} // namespace mym
