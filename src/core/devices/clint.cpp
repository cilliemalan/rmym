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

} // namespace

bool Clint::read(Hart& hart, u64 offset, unsigned size, u64& value) {
    if ((size != 4 && size != 8) || (offset & (size - 1)) != 0) {
        return false;
    }
    if (offset == reg_msip && hart.id() == 0) {
        value = hart.msip ? 1 : 0;
    } else if (hits(offset, size, reg_mtimecmp + 8 * u64{hart.id()})) {
        value = part(hart.mtimecmp, offset, size);
    } else if (hits(offset, size, reg_mtime)) {
        value = part(hart.mtime(), offset, size);
    } else {
        value = 0;
    }
    return true;
}

bool Clint::write(Hart& hart, u64 offset, unsigned size, u64 value) {
    if ((size != 4 && size != 8) || (offset & (size - 1)) != 0) {
        return false;
    }
    if (offset == reg_msip && hart.id() == 0) {
        hart.msip = (value & 1) != 0;
        hart.end_burst();
    } else if (hits(offset, size, reg_mtimecmp + 8 * u64{hart.id()})) {
        if (size == 8) {
            hart.mtimecmp = value;
        } else {
            const unsigned shift = static_cast<unsigned>(offset & 4) * 8;
            hart.mtimecmp =
                (hart.mtimecmp & ~(u64{0xffff'ffffu} << shift)) | ((value & 0xffff'ffffu) << shift);
        }
        hart.end_burst(); // the timer deadline moved
    }
    return true;
}

} // namespace mym
