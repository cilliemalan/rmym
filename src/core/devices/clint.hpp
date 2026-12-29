#pragma once

#include "core/bus.hpp"

namespace mym {

/// The core-local interruptor, at the SiFive CLINT register layout
/// (BEH-DEV-010): a software-interrupt bit and a timer comparator per hart,
/// and the timer.
///
/// The state lives in the harts. `mtime` is the reading hart's own view of
/// time (BEH-TIME-004) and cannot be written: guest time is a function of
/// retired instructions only (BEH-TIME-001).
///
/// Milestone 1: one hart, so every register belongs to the accessing hart.
class Clint final : public Device {
public:
    bool read(Hart& hart, u64 offset, unsigned size, u64& value) override;
    bool write(Hart& hart, u64 offset, unsigned size, u64 value) override;
    void reset() override {}
};

} // namespace mym
