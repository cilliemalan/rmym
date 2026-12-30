#include "core/devices/uart.hpp"

#include <algorithm>

#include "core/devices/plic.hpp"
#include "core/snapshot.hpp"

namespace mym {

namespace {

// Register offsets.
constexpr u64 reg_data = 0;               // RBR, THR; divisor low when DLAB is set
constexpr u64 reg_interrupt_enable = 1;   // IER; divisor high when DLAB is set
constexpr u64 reg_interrupt_identity = 2; // IIR on read, FCR on write
constexpr u64 reg_line_control = 3;
constexpr u64 reg_modem_control = 4;
constexpr u64 reg_line_status = 5;
constexpr u64 reg_modem_status = 6;
constexpr u64 reg_scratch = 7;

constexpr u8 ier_receive = 0x01;
constexpr u8 ier_transmit_empty = 0x02;
constexpr u8 iir_none = 0x01;
constexpr u8 iir_transmit_empty = 0x02;
constexpr u8 iir_receive = 0x04;
constexpr u8 iir_fifos_enabled = 0xc0;
constexpr u8 fcr_enable = 0x01;
constexpr u8 lcr_divisor_latch = 0x80;
constexpr u8 lsr_data_ready = 0x01;
constexpr u8 lsr_transmit_idle = 0x60; // holding register and shifter both empty
constexpr u8 msr_ready = 0xb0;         // carrier detect, data set ready, clear to send

} // namespace

u8 Uart::interrupt_identity() const noexcept {
    if ((interrupt_enable_ & ier_receive) != 0 && !receive_.empty()) {
        return iir_receive;
    }
    if ((interrupt_enable_ & ier_transmit_empty) != 0 && transmit_empty_pending_) {
        return iir_transmit_empty;
    }
    return iir_none;
}

void Uart::connect(Plic& plic, u32 source) noexcept {
    plic_ = &plic;
    plic_source_ = source;
}

/// Puts the level of the interrupt line on the interrupt controller. Called
/// with the mutex held, after anything that can change the level.
void Uart::drive_interrupt() {
    if (plic_ != nullptr) {
        plic_->set_level(plic_source_, interrupt_identity() != iir_none);
    }
}

bool Uart::interrupt_pending() const {
    const std::lock_guard lock(mutex_);
    return interrupt_identity() != iir_none;
}

bool Uart::read(Hart& /*hart*/, u64 offset, unsigned size, u64& value) {
    if (size != 1) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    const bool divisor_latch = (line_control_ & lcr_divisor_latch) != 0;
    u8 result = 0;
    switch (offset) {
    case reg_data:
        if (divisor_latch) {
            result = divisor_low_;
        } else if (!receive_.empty()) {
            result = receive_.front();
            receive_.pop_front();
        }
        break;
    case reg_interrupt_enable:
        result = divisor_latch ? divisor_high_ : interrupt_enable_;
        break;
    case reg_interrupt_identity:
        result = interrupt_identity();
        if (result == iir_transmit_empty) {
            transmit_empty_pending_ = false; // reading the cause acknowledges it
        }
        if ((fifo_control_ & fcr_enable) != 0) {
            result |= iir_fifos_enabled;
        }
        break;
    case reg_line_control:
        result = line_control_;
        break;
    case reg_modem_control:
        result = modem_control_;
        break;
    case reg_line_status:
        result = lsr_transmit_idle;
        if (!receive_.empty()) {
            result |= lsr_data_ready;
        }
        break;
    case reg_modem_status:
        result = msr_ready;
        break;
    case reg_scratch:
        result = scratch_;
        break;
    default:
        break; // the rest of the page reads as zero
    }
    drive_interrupt();
    value = result;
    return true;
}

bool Uart::write(Hart& /*hart*/, u64 offset, unsigned size, u64 value) {
    if (size != 1) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    const bool divisor_latch = (line_control_ & lcr_divisor_latch) != 0;
    const u8 byte = static_cast<u8>(value);
    switch (offset) {
    case reg_data:
        if (divisor_latch) {
            divisor_low_ = byte;
        } else {
            transmit_.push_back(byte);
            transmit_empty_pending_ = true;
        }
        break;
    case reg_interrupt_enable:
        if (divisor_latch) {
            divisor_high_ = byte;
        } else {
            // Enabling the transmitter-empty interrupt raises it at once,
            // since the transmitter is always empty.
            if ((byte & ier_transmit_empty) != 0 && (interrupt_enable_ & ier_transmit_empty) == 0) {
                transmit_empty_pending_ = true;
            }
            interrupt_enable_ = byte & 0x0f;
        }
        break;
    case reg_interrupt_identity:
        fifo_control_ = byte & fcr_enable;
        break;
    case reg_line_control:
        line_control_ = byte;
        break;
    case reg_modem_control:
        modem_control_ = byte & 0x1f;
        break;
    case reg_scratch:
        scratch_ = byte;
        break;
    default:
        break; // status registers and the rest of the page ignore writes
    }
    drive_interrupt();
    return true;
}

void Uart::reset() {
    const std::lock_guard lock(mutex_);
    receive_.clear();
    interrupt_enable_ = 0;
    fifo_control_ = 0;
    line_control_ = 0;
    modem_control_ = 0;
    scratch_ = 0;
    divisor_low_ = 0;
    divisor_high_ = 0;
    transmit_empty_pending_ = false;
    drive_interrupt();
}

void Uart::supply(const u8* data, std::size_t size) {
    const std::lock_guard lock(mutex_);
    receive_.insert(receive_.end(), data, data + size);
    drive_interrupt();
}

void Uart::transmit(const u8* data, std::size_t size) {
    const std::lock_guard lock(mutex_);
    transmit_.insert(transmit_.end(), data, data + size);
}

std::size_t Uart::receive(u8* buffer, std::size_t capacity) {
    const std::lock_guard lock(mutex_);
    const std::size_t count = std::min(capacity, receive_.size());
    const auto end = receive_.begin() + static_cast<std::ptrdiff_t>(count);
    std::copy(receive_.begin(), end, buffer);
    receive_.erase(receive_.begin(), end);
    drive_interrupt(); // the received-data interrupt falls once the queue is empty
    return count;
}

std::size_t Uart::take(u8* buffer, std::size_t capacity) noexcept {
    const std::lock_guard lock(mutex_);
    const std::size_t count = std::min(capacity, transmit_.size() - transmit_taken_);
    std::copy_n(transmit_.begin() + static_cast<std::ptrdiff_t>(transmit_taken_), count, buffer);
    transmit_taken_ += count;
    if (transmit_taken_ == transmit_.size()) {
        transmit_.clear();
        transmit_taken_ = 0;
    }
    return count;
}

void Uart::save(SnapshotWriter& out) const {
    const std::lock_guard lock(mutex_);
    for (const u8 value : {interrupt_enable_, fifo_control_, line_control_, modem_control_,
                           scratch_, divisor_low_, divisor_high_}) {
        out.byte(value);
    }
    out.flag(transmit_empty_pending_);
    const std::vector<u8> received(receive_.begin(), receive_.end());
    out.counted(received);
    // What the guest transmitted and the frontend has not yet taken is the
    // machine's to keep (INT-DEV-002).
    out.counted(std::span<const u8>(transmit_).subspan(transmit_taken_));
}

void Uart::load(SnapshotReader& in) {
    const std::lock_guard lock(mutex_);
    // Each register holds what a write of it leaves: the writes mask them.
    interrupt_enable_ = in.byte() & 0x0f;
    fifo_control_ = in.byte() & fcr_enable;
    line_control_ = in.byte();
    modem_control_ = in.byte() & 0x1f;
    scratch_ = in.byte();
    divisor_low_ = in.byte();
    divisor_high_ = in.byte();
    transmit_empty_pending_ = in.flag();
    const std::span<const u8> received = in.counted();
    receive_.assign(received.begin(), received.end());
    const std::span<const u8> transmitted = in.counted();
    transmit_.assign(transmitted.begin(), transmitted.end());
    transmit_taken_ = 0;
}

} // namespace mym
