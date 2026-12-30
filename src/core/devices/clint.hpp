#pragma once

#include "core/bus.hpp"

namespace mym {

/// The core-local interruptor, at the SiFive CLINT register layout
/// (BEH-DEV-010): a software-interrupt bit and a timer comparator per hart,
/// and the timer.
///
/// The state lives in the harts, and any hart may read and write any hart's
/// registers. `mtime` is the accessing hart's own view of time
/// (BEH-TIME-004). A guest may set it, for every hart at once; it then
/// advances from the value written, still only as instructions retire
/// (BEH-TIME-001).
class Clint final : public Device {
public:
    /// With no harts given, the only hart is whichever makes an access.
    Clint() = default;
    /// `harts` points at `hart_count` harts, which must outlive the device.
    Clint(Hart* harts, u32 hart_count) noexcept : harts_(harts), hart_count_(hart_count) {}

    bool read(Hart& hart, u64 offset, unsigned size, u64& value) override;
    bool write(Hart& hart, u64 offset, unsigned size, u64 value) override;
    void reset() override {}

private:
    Hart* hart_at(u64 index, Hart& accessing) const noexcept;

    Hart* harts_ = nullptr;
    u32 hart_count_ = 0;
};

} // namespace mym
