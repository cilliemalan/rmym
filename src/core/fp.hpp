#pragma once

#include <bit>
#include <cfenv>

#include "core/bits.hpp"

/// Floating-point helpers. Arithmetic runs on the host FPU (ADR-0002); what is
/// here is the part RISC-V defines exactly and hosts disagree on: NaN boxing,
/// canonical NaNs, comparisons, minimum and maximum, classification, and
/// conversion to integers (BEH-FP-002, BEH-FP-003).
namespace mym::fp {

inline constexpr u32 canonical_nan32 = 0x7fc0'0000u;
inline constexpr u64 canonical_nan64 = 0x7ff8'0000'0000'0000u;

/// Accrued exception flags, as in `fflags`.
namespace flag {
inline constexpr u32 inexact = 1;
inline constexpr u32 underflow = 2;
inline constexpr u32 overflow = 4;
inline constexpr u32 divide_by_zero = 8;
inline constexpr u32 invalid = 16;
} // namespace flag

/// Rounding modes, as in `frm` and the `rm` field.
namespace rounding {
inline constexpr unsigned nearest_even = 0;
inline constexpr unsigned toward_zero = 1;
inline constexpr unsigned down = 2;
inline constexpr unsigned up = 3;
inline constexpr unsigned nearest_max_magnitude = 4;
inline constexpr unsigned dynamic = 7;
} // namespace rounding

/// The single-precision value held in a 64-bit register: the low half if the
/// high half is all ones, the canonical NaN otherwise.
constexpr u32 unbox(u64 reg) noexcept {
    return (reg >> 32) == 0xffff'ffffu ? static_cast<u32>(reg) : canonical_nan32;
}

/// A single-precision value as it is stored in a 64-bit register.
constexpr u64 box(u32 value) noexcept {
    return 0xffff'ffff'0000'0000u | value;
}

constexpr bool is_nan(u32 v) noexcept {
    return (v & 0x7fff'ffffu) > 0x7f80'0000u;
}
constexpr bool is_nan(u64 v) noexcept {
    return (v & 0x7fff'ffff'ffff'ffffu) > 0x7ff0'0000'0000'0000u;
}
constexpr bool is_signalling(u32 v) noexcept {
    return is_nan(v) && (v & 0x0040'0000u) == 0;
}
constexpr bool is_signalling(u64 v) noexcept {
    return is_nan(v) && (v & 0x0008'0000'0000'0000u) == 0;
}
constexpr bool is_infinite(u32 v) noexcept {
    return (v & 0x7fff'ffffu) == 0x7f80'0000u;
}
constexpr bool is_infinite(u64 v) noexcept {
    return (v & 0x7fff'ffff'ffff'ffffu) == 0x7ff0'0000'0000'0000u;
}
constexpr bool is_zero(u32 v) noexcept {
    return (v & 0x7fff'ffffu) == 0;
}
constexpr bool is_zero(u64 v) noexcept {
    return (v & 0x7fff'ffff'ffff'ffffu) == 0;
}
constexpr bool has_zero_exponent(u32 v) noexcept {
    return (v & 0x7f80'0000u) == 0;
}
constexpr bool has_zero_exponent(u64 v) noexcept {
    return (v & 0x7ff0'0000'0000'0000u) == 0;
}
constexpr bool sign(u32 v) noexcept {
    return (v >> 31) != 0;
}
constexpr bool sign(u64 v) noexcept {
    return (v >> 63) != 0;
}
constexpr u32 negate(u32 v) noexcept {
    return v ^ 0x8000'0000u;
}
constexpr u64 negate(u64 v) noexcept {
    return v ^ 0x8000'0000'0000'0000u;
}
constexpr u32 canonical_nan(u32 /*tag*/) noexcept {
    return canonical_nan32;
}
constexpr u64 canonical_nan(u64 /*tag*/) noexcept {
    return canonical_nan64;
}

inline float value(u32 bits) noexcept {
    return std::bit_cast<float>(bits);
}
inline double value(u64 bits) noexcept {
    return std::bit_cast<double>(bits);
}

/// The bits of an arithmetic result, with any NaN replaced by the canonical
/// one, as RISC-V requires and hosts do not do.
inline u32 result(float v) noexcept {
    const u32 bits = std::bit_cast<u32>(v);
    return is_nan(bits) ? canonical_nan32 : bits;
}
inline u64 result(double v) noexcept {
    const u64 bits = std::bit_cast<u64>(v);
    return is_nan(bits) ? canonical_nan64 : bits;
}

/// Whether a fused multiply-add of a and b is the invalid product of infinity
/// and zero. RISC-V raises the invalid flag for it even when the addend is a
/// quiet NaN; hosts differ.
template <typename Bits>
constexpr bool is_invalid_product(Bits a, Bits b) noexcept {
    return (is_infinite(a) && is_zero(b)) || (is_zero(a) && is_infinite(b));
}

/// fmin and fmax: a number beats a NaN, -0 is less than +0, and only a
/// signalling NaN is invalid.
template <typename Bits>
constexpr Bits min_max(Bits a, Bits b, bool want_max, u32& flags) noexcept {
    if (is_signalling(a) || is_signalling(b)) {
        flags |= flag::invalid;
    }
    const bool a_nan = is_nan(a);
    const bool b_nan = is_nan(b);
    if (a_nan && b_nan) {
        return canonical_nan(a);
    }
    if (a_nan) {
        return b;
    }
    if (b_nan) {
        return a;
    }
    // Sign-magnitude comparison of the bit patterns orders every number,
    // including the two zeroes.
    const bool a_less = sign(a) != sign(b) ? sign(a) : (sign(a) ? a > b : a < b);
    return a_less == want_max ? b : a;
}

/// Comparison kinds, numbered as the funct3 field of the instructions.
namespace comparison {
inline constexpr unsigned less_or_equal = 0;
inline constexpr unsigned less = 1;
inline constexpr unsigned equal = 2;
} // namespace comparison

/// fle, flt and feq. A NaN operand compares false; it is invalid for the
/// ordered comparisons, and for equality only if it is signalling.
template <typename Bits>
inline bool compare(Bits a, Bits b, unsigned kind, u32& flags) noexcept {
    if (is_nan(a) || is_nan(b)) {
        if (kind != comparison::equal || is_signalling(a) || is_signalling(b)) {
            flags |= flag::invalid;
        }
        return false;
    }
    const auto x = value(a);
    const auto y = value(b);
    switch (kind) {
    case comparison::less_or_equal:
        return x <= y;
    case comparison::less:
        return x < y;
    default:
        return x == y;
    }
}

/// The ten-bit mask fclass produces.
template <typename Bits>
constexpr u64 classify(Bits v) noexcept {
    const bool negative = sign(v);
    if (is_nan(v)) {
        return is_signalling(v) ? 0x100 : 0x200;
    }
    if (is_infinite(v)) {
        return negative ? 0x001 : 0x080;
    }
    if (is_zero(v)) {
        return negative ? 0x008 : 0x010;
    }
    if (has_zero_exponent(v)) {
        return negative ? 0x004 : 0x020;
    }
    return negative ? 0x002 : 0x040;
}

/// A single-precision value widened to double precision, exactly and without
/// touching the host's exception flags. NaNs become the canonical NaN.
inline u64 widen(u32 v) noexcept {
    if (is_nan(v)) {
        return canonical_nan64;
    }
    return std::bit_cast<u64>(static_cast<double>(value(v)));
}

/// Converts a double to an integer of `width` bits (32 or 64), signed or
/// unsigned, under rounding mode `rm` (0 to 4). Gives the results RISC-V
/// specifies for NaNs and out-of-range values, and adds the invalid or inexact
/// flag to `flags`. A 32-bit result is sign-extended. Done with integer
/// arithmetic so that the result is the same on every host (BEH-FP-002).
constexpr u64 to_integer(u64 bits, unsigned rm, bool is_signed, unsigned width,
                         u32& flags) noexcept {
    const u64 top_bit = u64{1} << (width - 1);
    const u64 largest = is_signed ? top_bit - 1 : top_bit | (top_bit - 1);
    const u64 smallest_magnitude = is_signed ? top_bit : 0;
    const auto finish = [width](u64 v) { return width == 32 ? sext32(v) : v; };
    const auto out_of_range = [&](bool toward_negative) {
        flags |= flag::invalid;
        return finish(toward_negative ? (u64{0} - smallest_magnitude) : largest);
    };

    const bool negative = sign(bits);
    const unsigned exponent = static_cast<unsigned>((bits >> 52) & 0x7ff);
    const u64 fraction = bits & ((u64{1} << 52) - 1);
    if (exponent == 0x7ff) {
        // A NaN converts as positive infinity does.
        return out_of_range(fraction == 0 && negative);
    }
    if (exponent == 0 && fraction == 0) {
        return 0;
    }

    // The value is significand * 2^scale.
    const u64 significand = exponent != 0 ? fraction | (u64{1} << 52) : fraction;
    const int scale = static_cast<int>(exponent != 0 ? exponent : 1) - 1075;
    u64 magnitude = 0;
    bool inexact = false;
    if (scale >= 0) {
        if (scale > 11) {
            return out_of_range(negative);
        }
        magnitude = significand << scale;
    } else {
        const unsigned shift = static_cast<unsigned>(-scale);
        bool above_half = false;
        bool exactly_half = false;
        if (shift > 63) {
            // Less than a quarter in magnitude, and not zero.
            inexact = true;
        } else {
            magnitude = significand >> shift;
            const u64 remainder = significand & ((u64{1} << shift) - 1);
            const u64 half = u64{1} << (shift - 1);
            inexact = remainder != 0;
            above_half = remainder > half;
            exactly_half = remainder == half;
        }
        bool round_up = false;
        switch (rm) {
        case rounding::nearest_even:
            round_up = above_half || (exactly_half && (magnitude & 1) != 0);
            break;
        case rounding::down:
            round_up = negative && inexact;
            break;
        case rounding::up:
            round_up = !negative && inexact;
            break;
        case rounding::nearest_max_magnitude:
            round_up = above_half || exactly_half;
            break;
        default: // toward zero
            break;
        }
        magnitude += round_up ? 1 : 0;
    }

    if (negative ? magnitude > smallest_magnitude : magnitude > largest) {
        return out_of_range(negative);
    }
    if (inexact) {
        flags |= flag::inexact;
    }
    return finish(negative ? u64{0} - magnitude : magnitude);
}

/// The host rounding mode that stands in for a RISC-V one. Round-to-nearest
/// with ties away from zero has no host equivalent and uses ties-to-even
/// (BEH-FP-005).
inline int host_rounding(unsigned rm) noexcept {
    switch (rm) {
    case rounding::toward_zero:
        return FE_TOWARDZERO;
    case rounding::down:
        return FE_DOWNWARD;
    case rounding::up:
        return FE_UPWARD;
    default:
        return FE_TONEAREST;
    }
}

/// Takes the host's accrued exception flags, clearing them, as `fflags` bits.
inline u32 take_host_flags() noexcept {
    const int raised = std::fetestexcept(FE_ALL_EXCEPT);
    if (raised == 0) {
        return 0;
    }
    std::feclearexcept(FE_ALL_EXCEPT);
    u32 flags = 0;
    flags |= (raised & FE_INEXACT) != 0 ? flag::inexact : 0;
    flags |= (raised & FE_UNDERFLOW) != 0 ? flag::underflow : 0;
    flags |= (raised & FE_OVERFLOW) != 0 ? flag::overflow : 0;
    flags |= (raised & FE_DIVBYZERO) != 0 ? flag::divide_by_zero : 0;
    flags |= (raised & FE_INVALID) != 0 ? flag::invalid : 0;
    return flags;
}

} // namespace mym::fp
