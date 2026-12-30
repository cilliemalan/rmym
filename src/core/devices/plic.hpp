#pragma once

#include <mutex>

#include "core/bus.hpp"

namespace mym {

/// The platform-level interrupt controller (BEH-DEV-020), as the RISC-V PLIC
/// specification defines it, with an M-mode and an S-mode context per hart:
/// context 2h is hart h's M-mode, and 2h + 1 its S-mode.
///
/// Every source is level-triggered: a device holds its line high while it
/// wants service. A source is pending while its line is high and its
/// interrupt has not been claimed and left uncompleted.
class Plic final : public Device {
public:
    /// Sources are numbered from 1; source 0 does not exist.
    static constexpr u32 source_count = platform::plic_sources + 1;
    static constexpr u32 max_priority = 7;

    /// `harts` points at `hart_count` harts, which must outlive the device.
    Plic(Hart* harts, u32 hart_count);

    bool read(Hart& hart, u64 offset, unsigned size, u64& value) override;
    bool write(Hart& hart, u64 offset, unsigned size, u64 value) override;
    void reset() override;
    void save(SnapshotWriter& out) const override;
    void load(SnapshotReader& in) override;

    /// Sets the level of a source's interrupt line. Safe from any thread.
    void set_level(u32 source, bool high);

private:
    static constexpr u32 max_contexts = 2 * 64;

    u32 pending() const noexcept { return levels_ & ~claimed_; }
    u32 claim(u32 context) noexcept;
    void update_lines() noexcept;

    Hart* harts_;
    u32 context_count_;
    mutable std::mutex mutex_;
    u32 priority_[source_count] = {};
    /// One bit per source: the level of its line, and whether its interrupt
    /// has been claimed and not yet completed.
    u32 levels_ = 0;
    u32 claimed_ = 0;
    u32 enable_[max_contexts] = {};
    u32 threshold_[max_contexts] = {};
};

} // namespace mym
