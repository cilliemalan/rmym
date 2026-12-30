#include "core/devices/clint.hpp"

#include "core/hart.hpp"

namespace mym {

namespace {

constexpr u64 reg_msip = 0x0000;
constexpr u64 reg_mtimecmp = 0x4000;
constexpr u64 reg_mtime = 0xbff8;

/// Whether an access of `size` at `offset` is to all or an aligned half of
/// the 64-bit register at `reg`.
constexpr bool hits(u64 offset, unsigned size, u64 reg) noexcept {
    return (size == 8 && offset == reg) || (size == 4 && (offset == reg || offset == reg + 4));
}

/// The part of 64-bit `value` an access of `size` at `offset` reads.
constexpr u64 part(u64 value, u64 offset, unsigned size) noexcept {
    return size == 8 ? value : (value >> ((offset & 4) * 8)) & 0xffff'ffffu;
}

/// 64-bit `old` with the part an access of `size` at `offset` writes replaced.
constexpr u64 merged(u64 old, u64 offset, unsigned size, u64 value) noexcept {
    if (size == 8) {
        return value;
    }
    const unsigned shift = static_cast<unsigned>(offset & 4) * 8;
    return (old & ~(u64{0xffff'ffffu} << shift)) | ((value & 0xffff'ffffu) << shift);
}

/// Has a hart whose registers `accessing` changed look at its interrupts
/// again.
void changed(Hart& target, Hart& accessing) noexcept {
    if (&target == &accessing) {
        target.end_burst();
    } else {
        // A hart that waits takes the interrupt at the time it is raised.
        target.post(post::interrupt, &accessing);
    }
}

} // namespace

/// The hart whose registers have a given index, or null if there is none.
Hart* Clint::hart_at(u64 index, Hart& accessing) const noexcept {
    if (harts_ == nullptr) {
        return index == accessing.id() ? &accessing : nullptr;
    }
    return index < hart_count_ ? &harts_[index] : nullptr;
}

bool Clint::read(Hart& hart, u64 offset, unsigned size, u64& value) {
    if ((size != 4 && size != 8) || (offset & (size - 1)) != 0) {
        return false;
    }
    u64 result = 0;
    if (offset < reg_mtimecmp) {
        // The software-interrupt bits, a 32-bit register for each hart.
        for (unsigned byte = 0; byte < size; byte += 4) {
            const Hart* const target = hart_at((offset - reg_msip + byte) / 4, hart);
            if (target != nullptr && target->msip.load(std::memory_order_relaxed)) {
                result |= u64{1} << (8 * byte);
            }
        }
    } else if (offset < reg_mtime) {
        const Hart* const target = hart_at((offset - reg_mtimecmp) / 8, hart);
        result = target != nullptr ? part(target->mtimecmp, offset, size) : 0;
    } else if (hits(offset, size, reg_mtime)) {
        result = part(hart.mtime(), offset, size);
    }
    value = result;
    return true;
}

bool Clint::write(Hart& hart, u64 offset, unsigned size, u64 value) {
    if ((size != 4 && size != 8) || (offset & (size - 1)) != 0) {
        return false;
    }
    if (offset < reg_mtimecmp) {
        for (unsigned byte = 0; byte < size; byte += 4) {
            if (Hart* const target = hart_at((offset - reg_msip + byte) / 4, hart)) {
                target->msip.store(((value >> (8 * byte)) & 1) != 0, std::memory_order_seq_cst);
                changed(*target, hart);
            }
        }
    } else if (offset < reg_mtime) {
        if (Hart* const target = hart_at((offset - reg_mtimecmp) / 8, hart)) {
            target->mtimecmp = merged(target->mtimecmp, offset, size, value);
            changed(*target, hart); // the timer deadline moved
        }
    } else if (hits(offset, size, reg_mtime)) {
        // One timer, which every hart reads by its own clock: what it is
        // set to, it is set to for them all.
        hart.set_mtime(merged(hart.mtime(), offset, size, value));
        const u64 moved = hart.mtime_offset.load(std::memory_order_relaxed);
        for (u32 index = 0; index < hart_count_; ++index) {
            harts_[index].mtime_offset.store(moved, std::memory_order_seq_cst);
            changed(harts_[index], hart);
        }
        hart.end_burst();
    }
    return true;
}

} // namespace mym
