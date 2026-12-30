#pragma once

#include "core/bits.hpp"

namespace mym {

class Bus;
class Hart;
class Power;
class Uart;

/// The supervisor binary interface mym provides in kernel boot (BEH-SBI), in
/// the place of firmware: it puts a hart in the state a kernel is entered in,
/// and answers the kernel's environment calls.
///
/// It is written for what a Linux kernel does on this machine. It follows
/// version 2.0 of the RISC-V SBI specification and has the base, timer,
/// system reset and debug console extensions and, for a kernel that runs on
/// several harts, the IPI, remote fence and hart state management
/// extensions; every other is reported absent.
///
/// It keeps no state of its own (BEH-SBI-007): what a call changes is a
/// hart's, the UART's or the power device's, so a digest or a snapshot of
/// those is one of the machine. Which harts are started is state of the
/// harts.
///
/// A call runs on the calling hart's thread. What it asks of another hart
/// it posts to that hart, which acts on it itself (IMP-THR-006).
class Sbi {
public:
    /// The devices and the `hart_count` harts a call can reach. They must
    /// outlive the SBI.
    Sbi(Bus& bus, Uart& uart, Power& power, Hart* harts, u32 hart_count) noexcept
        : bus_(bus), uart_(uart), power_(power), harts_(harts), hart_count_(hart_count) {}

    /// Takes a hart from its reset state, with its program counter at the
    /// kernel, to the state the kernel is entered in (BEH-BOOT-008). Hart 0
    /// is entered; the others are left stopped, for the kernel to start.
    void start(Hart& hart) const;

    /// Answers the call a hart made by executing `ecall` in S-mode: reads the
    /// extension, function and arguments from a7, a6 and a0 to a5, and leaves
    /// the error in a0 and the value in a1 (BEH-SBI-001). The caller retires
    /// the instruction.
    void call(Hart& hart);

private:
    struct Result {
        u64 error;
        u64 value;
    };

    Result base(Hart& hart, u64 function);
    Result timer(Hart& hart, u64 function);
    Result system_reset(Hart& hart, u64 function);
    Result console(Hart& hart, u64 function);
    Result ipi(Hart& hart, u64 function);
    Result remote_fence(Hart& hart, u64 function);
    Result hart_state(Hart& hart, u64 function);
    u8* guest_bytes(u64 address_low, u64 address_high, u64 length);
    bool named_harts(u64 mask, u64 base, u64& harts) const noexcept;

    Bus& bus_;
    Uart& uart_;
    Power& power_;
    Hart* harts_;
    u32 hart_count_;
};

} // namespace mym
