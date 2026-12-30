#pragma once

#include <cstddef>
#include <deque>
#include <mutex>
#include <vector>

#include "core/bus.hpp"

namespace mym {

class Plic;

/// A 16550-compatible UART (BEH-DEV-030, BEH-DEV-031).
///
/// Transmission is instantaneous: a byte written by the guest is at once
/// available to the frontend, and is kept until the frontend takes it.
/// Bytes from the frontend queue up without limit and are never discarded,
/// so the guest's FIFO-reset and baud-rate settings have no effect on them.
class Uart final : public Device {
public:
    /// Connects the interrupt line to a source of the interrupt controller,
    /// which must outlive the UART. Unconnected, the line goes nowhere.
    void connect(Plic& plic, u32 source) noexcept;

    bool read(Hart& hart, u64 offset, unsigned size, u64& value) override;
    bool write(Hart& hart, u64 offset, unsigned size, u64 value) override;

    /// Clears the registers and the receive queue. Transmitted bytes the
    /// frontend has not yet taken are kept (INT-DEV-002).
    void reset() override;
    void save(SnapshotWriter& out) const override;
    void load(SnapshotReader& in) override;

    /// Queues bytes from the frontend for the guest to receive.
    void supply(const u8* data, std::size_t size);

    /// Moves up to `capacity` transmitted bytes into `buffer`; returns how many.
    std::size_t take(u8* buffer, std::size_t capacity) noexcept;

    /// Transmits bytes on the guest's behalf without touching a register, as
    /// the SBI's debug console does (BEH-SBI-006). They join what the guest
    /// transmits through the registers, in order.
    void transmit(const u8* data, std::size_t size);

    /// Moves up to `capacity` received bytes into `buffer` on the guest's
    /// behalf, as its reads of the receive register would; returns how many.
    std::size_t receive(u8* buffer, std::size_t capacity);

    /// The level of the interrupt line.
    bool interrupt_pending() const;

private:
    u8 interrupt_identity() const noexcept;
    void drive_interrupt();

    Plic* plic_ = nullptr;
    u32 plic_source_ = 0;
    mutable std::mutex mutex_;
    std::deque<u8> receive_;
    std::vector<u8> transmit_;
    std::size_t transmit_taken_ = 0;
    u8 interrupt_enable_ = 0;
    u8 fifo_control_ = 0;
    u8 line_control_ = 0;
    u8 modem_control_ = 0;
    u8 scratch_ = 0;
    u8 divisor_low_ = 0;
    u8 divisor_high_ = 0;
    /// Whether the transmitter-empty interrupt is waiting to be acknowledged.
    bool transmit_empty_pending_ = false;
};

} // namespace mym
