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

// Errors, in a0.
constexpr u64 success = 0;
constexpr u64 not_supported = static_cast<u64>(i64{-2});
constexpr u64 invalid_parameter = static_cast<u64>(i64{-3});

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

constexpr bool is_implemented(u64 extension) noexcept {
    return extension == extension_base || extension == extension_timer ||
           extension == extension_reset || extension == extension_console;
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
        hart.note_write(hart.x[a1], length);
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

} // namespace mym
