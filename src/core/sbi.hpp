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
/// system reset and debug console extensions; every other is reported absent.
///
/// It keeps no state of its own (BEH-SBI-007): what a call changes is the
/// hart's, the UART's or the power device's, so a digest or a snapshot of
/// those is one of the machine.
class Sbi {
public:
    /// The devices a call can reach. They must outlive the SBI.
    Sbi(Bus& bus, Uart& uart, Power& power) noexcept : bus_(bus), uart_(uart), power_(power) {}

    /// Takes a hart from its reset state, with its program counter at the
    /// kernel, to the state the kernel is entered in (BEH-BOOT-008).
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
    u8* guest_bytes(u64 address_low, u64 address_high, u64 length);

    Bus& bus_;
    Uart& uart_;
    Power& power_;
};

} // namespace mym
