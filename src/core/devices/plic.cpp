#include "core/devices/plic.hpp"

#include <algorithm>
#include <bit>

#include "core/hart.hpp"
#include "core/snapshot.hpp"

namespace mym {

namespace {

// Register layout.
constexpr u64 priority_base = 0x00'0000;
constexpr u64 pending_base = 0x00'1000;
constexpr u64 enable_base = 0x00'2000;
constexpr u64 enable_stride = 0x80;
constexpr u64 context_base = 0x20'0000;
constexpr u64 context_stride = 0x1000;
constexpr u64 context_threshold = 0;
constexpr u64 context_claim = 4;

} // namespace

Plic::Plic(Hart* harts, u32 hart_count) : harts_(harts), context_count_(2 * hart_count) {}

void Plic::reset() {
    const std::lock_guard lock(mutex_);
    std::fill(std::begin(priority_), std::end(priority_), 0u);
    std::fill(std::begin(enable_), std::end(enable_), 0u);
    std::fill(std::begin(threshold_), std::end(threshold_), 0u);
    levels_ = 0;
    claimed_ = 0;
    update_lines();
}

void Plic::set_level(u32 source, bool high) {
    const std::lock_guard lock(mutex_);
    const u32 bit = u32{1} << source;
    const u32 updated = high ? levels_ | bit : levels_ & ~bit;
    if (updated != levels_) {
        levels_ = updated;
        update_lines();
    }
}

/// Claims the pending, enabled source of the highest priority for a context,
/// the lowest-numbered among equals. Returns 0 if there is none.
u32 Plic::claim(u32 context) noexcept {
    u32 best = 0;
    u32 candidates = pending() & enable_[context];
    while (candidates != 0) {
        const u32 source = static_cast<u32>(std::countr_zero(candidates));
        candidates &= candidates - 1;
        if (priority_[source] > priority_[best]) {
            best = source; // priority_[0] is always 0, and priority 0 never interrupts
        }
    }
    claimed_ |= best != 0 ? u32{1} << best : 0;
    return best;
}

/// Drives each context's external interrupt line: high while a pending,
/// enabled source has a priority above the context's threshold.
void Plic::update_lines() noexcept {
    for (u32 context = 0; context < context_count_; ++context) {
        bool high = false;
        u32 candidates = pending() & enable_[context];
        while (candidates != 0 && !high) {
            const u32 source = static_cast<u32>(std::countr_zero(candidates));
            candidates &= candidates - 1;
            high = priority_[source] > threshold_[context];
        }
        Hart& hart = harts_[context / 2];
        std::atomic<bool>& line = context % 2 == 0 ? hart.meip : hart.seip;
        if (line.exchange(high, std::memory_order_seq_cst) != high) {
            // Whichever thread this is, the hart looks at its lines again at
            // its next instruction boundary, and wakes if it waits.
            hart.post(post::interrupt);
        }
    }
}

bool Plic::read(Hart& /*hart*/, u64 offset, unsigned size, u64& value) {
    if (size != 4 || (offset & 3) != 0) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    u32 result = 0;
    if (offset < pending_base) {
        const u64 source = (offset - priority_base) / 4;
        result = source < source_count ? priority_[source] : 0;
    } else if (offset == pending_base) {
        result = pending();
    } else if (offset >= enable_base && offset < context_base) {
        const u64 context = (offset - enable_base) / enable_stride;
        const bool first_word = (offset - enable_base) % enable_stride == 0;
        result = context < context_count_ && first_word ? enable_[context] : 0;
    } else if (offset >= context_base) {
        const u64 context = (offset - context_base) / context_stride;
        const u64 reg = (offset - context_base) % context_stride;
        if (context < context_count_ && reg == context_threshold) {
            result = threshold_[context];
        } else if (context < context_count_ && reg == context_claim) {
            result = claim(static_cast<u32>(context));
            update_lines();
        }
    }
    value = result;
    return true;
}

bool Plic::write(Hart& /*hart*/, u64 offset, unsigned size, u64 value) {
    if (size != 4 || (offset & 3) != 0) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    const u32 word = static_cast<u32>(value);
    if (offset < pending_base) {
        const u64 source = (offset - priority_base) / 4;
        if (source != 0 && source < source_count) {
            priority_[source] = word & max_priority;
        }
    } else if (offset >= enable_base && offset < context_base) {
        const u64 context = (offset - enable_base) / enable_stride;
        if (context < context_count_ && (offset - enable_base) % enable_stride == 0) {
            enable_[context] = word & ~u32{1}; // there is no source 0
        }
    } else if (offset >= context_base) {
        const u64 context = (offset - context_base) / context_stride;
        const u64 reg = (offset - context_base) % context_stride;
        if (context < context_count_ && reg == context_threshold) {
            threshold_[context] = word & max_priority;
        } else if (context < context_count_ && reg == context_claim) {
            // Completion. It is ignored unless the source is enabled for the
            // context, as the specification says.
            if (word < source_count && ((enable_[context] >> word) & 1) != 0) {
                claimed_ &= ~(u32{1} << word);
            }
        }
    }
    update_lines();
    return true;
}

void Plic::save(SnapshotWriter& out) const {
    const std::lock_guard lock(mutex_);
    out.word(context_count_);
    for (const u32 priority : priority_) {
        out.word(priority);
    }
    out.word(levels_);
    out.word(claimed_);
    for (u32 context = 0; context < context_count_; ++context) {
        out.word(enable_[context]);
        out.word(threshold_[context]);
    }
}

void Plic::load(SnapshotReader& in) {
    using snapshot::require;
    const std::lock_guard lock(mutex_);
    require(in.word() == context_count_, "the PLIC is of another machine");
    for (u32 source = 0; source < source_count; ++source) {
        priority_[source] = in.word();
        require(priority_[source] <= max_priority && (source != 0 || priority_[source] == 0),
                "a PLIC priority is not one");
    }
    levels_ = in.word();
    claimed_ = in.word();
    require(((levels_ | claimed_) & 1) == 0, "the PLIC has a source 0");
    for (u32 context = 0; context < context_count_; ++context) {
        enable_[context] = in.word();
        threshold_[context] = in.word();
        require((enable_[context] & 1) == 0 && threshold_[context] <= max_priority,
                "a PLIC context is not one");
    }
    // The lines into the harts follow from all that.
    update_lines();
}

} // namespace mym
