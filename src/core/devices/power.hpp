#pragma once

#include <atomic>

#include "core/bus.hpp"

namespace mym {

/// What the guest has asked the machine to do through the power device.
enum class PowerRequest : u32 {
    none,
    power_off,
    reset,
};

/// The power and reset device, compatible with `sifive,test1` (BEH-DEV-001).
/// It records the guest's request and ends the hart's burst; the machine acts
/// on it at the instruction boundary.
class Power final : public Device {
public:
    bool read(Hart& hart, u64 offset, unsigned size, u64& value) override;
    bool write(Hart& hart, u64 offset, unsigned size, u64 value) override;
    void reset() override;
    void save(SnapshotWriter& out) const override;
    void load(SnapshotReader& in) override;

    /// Makes a request on the guest's behalf, as its write to the device
    /// would, and ends the hart's burst. The first request stands.
    void ask(Hart& hart, PowerRequest request, u32 exit_code = 0) noexcept;

    PowerRequest request() const noexcept { return request_.load(std::memory_order_acquire); }
    /// The exit code of a power-off request.
    u32 exit_code() const noexcept { return exit_code_.load(std::memory_order_relaxed); }
    /// The hart that made the request.
    u32 hart() const noexcept { return hart_.load(std::memory_order_relaxed); }

private:
    std::atomic<PowerRequest> request_{PowerRequest::none};
    std::atomic<u32> exit_code_{0};
    std::atomic<u32> hart_{0};
    /// Makes one of several harts that ask at once the first.
    std::atomic<bool> asked_{false};
};

} // namespace mym
