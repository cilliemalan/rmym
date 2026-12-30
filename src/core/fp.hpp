#pragma once

#include <bit>
#include <cfenv>

#include "core/bits.hpp"

/// Floating-point helpers. Arithmetic runs on the host FPU (ADR-0002); what is
/// here is the part RISC-V defines exactly and hosts disagree on: NaN boxing,
/// canonical NaNs, comparisons, minimum and maximum, classification, and
/// conversion to integers (BEH-FP-002, BEH-FP-003).
namespace mym::fp {

inline constexpr u16 canonical_nan16 = 0x7e00u;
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

/// The half-precision value held in a 64-bit register, and its boxed form.
constexpr u16 unbox16(u64 reg) noexcept {
    return (reg >> 16) == 0xffff'ffff'ffffu ? static_cast<u16>(reg) : canonical_nan16;
}
constexpr u64 box16(u16 value) noexcept {
    return 0xffff'ffff'ffff'0000u | value;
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

/// Whether a value rounded under `rm` (0 to 4) goes away from zero, given
/// what was discarded: whether it was more than, or exactly, half a unit in
/// the last place, whether anything was discarded at all, and whether the
/// kept part is odd.
constexpr bool rounds_away(unsigned rm, bool negative, bool above_half, bool exactly_half,
                           bool inexact, bool odd) noexcept {
    switch (rm) {
    case rounding::nearest_even:
        return above_half || (exactly_half && odd);
    case rounding::down:
        return negative && inexact;
    case rounding::up:
        return !negative && inexact;
    case rounding::nearest_max_magnitude:
        return above_half || exactly_half;
    default: // toward zero
        return false;
    }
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
        const bool round_up =
            rounds_away(rm, negative, above_half, exactly_half, inexact, (magnitude & 1) != 0);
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

/// A half-precision value widened to double precision, exactly (Zfhmin). A
/// NaN becomes the canonical NaN, and a signalling one is invalid.
constexpr u64 widen16(u16 v, u32& flags) noexcept {
    const u64 sign_bit = u64{v} >> 15 << 63;
    const unsigned exponent = (v >> 10) & 0x1f;
    const u64 fraction = v & 0x3ff;
    if (exponent == 0x1f) {
        if (fraction == 0) {
            return sign_bit | 0x7ff0'0000'0000'0000u;
        }
        flags |= (fraction & 0x200) == 0 ? flag::invalid : 0;
        return canonical_nan64;
    }
    if (exponent == 0) {
        if (fraction == 0) {
            return sign_bit;
        }
        // A subnormal is fraction * 2^-24. Its top set bit becomes the
        // implicit one.
        const unsigned top = 63 - static_cast<unsigned>(std::countl_zero(fraction));
        return sign_bit | (u64{top + 1023 - 24} << 52) |
               ((fraction << (52 - top)) & 0x000f'ffff'ffff'ffffu);
    }
    return sign_bit | (u64{exponent + 1023 - 15} << 52) | (fraction << 42);
}

/// A double narrowed to half precision under rounding mode `rm` (0 to 4),
/// with the flags IEEE 754 specifies. Tininess is detected after rounding,
/// as RISC-V requires. Done in integer arithmetic: hosts have no half type.
constexpr u16 narrow16(u64 bits, unsigned rm, u32& flags) noexcept {
    const bool negative = sign(bits);
    const u16 sign_bit = negative ? u16{0x8000} : u16{0};
    if (is_nan(bits)) {
        flags |= is_signalling(bits) ? flag::invalid : 0;
        return canonical_nan16;
    }
    if (is_infinite(bits)) {
        return sign_bit | 0x7c00;
    }
    if (is_zero(bits)) {
        return sign_bit;
    }
    // Normalise to significand * 2^(exponent - 52), with bit 52 set.
    u64 significand = bits & 0x000f'ffff'ffff'ffffu;
    int exponent = static_cast<int>((bits >> 52) & 0x7ff) - 1023;
    if (exponent == -1023) {
        const int shift = std::countl_zero(significand) - 11;
        significand <<= shift;
        exponent = -1022 - shift;
    } else {
        significand |= u64{1} << 52;
    }

    // Keeps the bits above `shift`, rounded, and reports whether any were lost.
    const auto rounded = [&](unsigned shift, bool& inexact) -> u64 {
        if (shift > 63) {
            inexact = true;
            return rounds_away(rm, negative, false, false, true, false) ? 1 : 0;
        }
        const u64 kept = significand >> shift;
        const u64 lost = significand & ((u64{1} << shift) - 1);
        const u64 half = u64{1} << (shift - 1);
        inexact = lost != 0;
        return kept +
               (rounds_away(rm, negative, lost > half, lost == half, inexact, (kept & 1) != 0) ? 1
                                                                                               : 0);
    };

    constexpr int min_exponent = -14;
    constexpr int max_exponent = 15;
    constexpr unsigned normal_shift = 42; // keeps the implicit bit and ten more
    bool inexact = false;
    if (exponent < min_exponent) {
        const unsigned shift = normal_shift + static_cast<unsigned>(min_exponent - exponent);
        const u64 result = rounded(shift, inexact);
        // It is tiny unless rounding with an unbounded exponent would have
        // reached the smallest normal number.
        bool unused = false;
        const bool reaches_normal =
            exponent == min_exponent - 1 && rounded(normal_shift, unused) == 0x800;
        flags |= inexact ? flag::inexact : 0;
        flags |= inexact && !reaches_normal ? flag::underflow : 0;
        return sign_bit | static_cast<u16>(result); // 0x400 is the smallest normal
    }
    u64 result = rounded(normal_shift, inexact);
    if (result == 0x800) {
        result = 0x400;
        ++exponent;
    }
    if (exponent > max_exponent) {
        flags |= flag::overflow | flag::inexact;
        // Overflow gives infinity, or the largest finite number when the
        // rounding mode points away from that infinity.
        const bool to_infinity =
            rm == rounding::nearest_even || rm == rounding::nearest_max_magnitude ||
            (rm == rounding::up && !negative) || (rm == rounding::down && negative);
        return sign_bit | (to_infinity ? u16{0x7c00} : u16{0x7bff});
    }
    flags |= inexact ? flag::inexact : 0;
    return sign_bit |
           static_cast<u16>((static_cast<unsigned>(exponent + 15) << 10) | (result & 0x3ff));
}

/// fround and froundnx (Zfa): rounds to an integer in the same format under
/// rounding mode `rm` (0 to 4). `report_inexact` adds the inexact flag when
/// the value changes.
template <typename Bits>
constexpr Bits round_to_integer(Bits v, unsigned rm, bool report_inexact, u32& flags) noexcept {
    constexpr int fraction_bits = sizeof(Bits) == 8 ? 52 : 23;
    constexpr int bias = sizeof(Bits) == 8 ? 1023 : 127;
    constexpr Bits one = static_cast<Bits>(Bits{bias} << fraction_bits);
    if (is_nan(v)) {
        flags |= is_signalling(v) ? flag::invalid : 0;
        return canonical_nan(v);
    }
    const bool negative = sign(v);
    const Bits sign_bit = v & negate(Bits{0});
    const Bits magnitude = v & static_cast<Bits>(~negate(Bits{0}));
    const int exponent = static_cast<int>(magnitude >> fraction_bits) - bias;
    if (exponent >= fraction_bits || magnitude == 0) {
        return v; // an integer already, or an infinity
    }
    Bits result = 0;
    if (exponent < 0) {
        // Less than one in magnitude: the result is zero or one.
        const bool is_half = magnitude == static_cast<Bits>(Bits{bias - 1} << fraction_bits);
        const bool up = rounds_away(rm, negative, exponent == -1 && !is_half, is_half, true, false);
        result = up ? one : Bits{0};
    } else {
        const Bits unit = static_cast<Bits>(Bits{1} << (fraction_bits - exponent));
        const Bits lost = magnitude & static_cast<Bits>(unit - 1);
        if (lost == 0) {
            return v;
        }
        const Bits kept = magnitude & static_cast<Bits>(~(unit - 1));
        const Bits half = unit >> 1;
        // With exponent 0 the units bit is the implicit one: the kept part
        // is 1, which is odd, as is the bias whose low bit `unit` then tests.
        const bool up =
            rounds_away(rm, negative, lost > half, lost == half, true, (kept & unit) != 0);
        result = static_cast<Bits>(kept + (up ? unit : Bits{0}));
    }
    flags |= report_inexact ? flag::inexact : 0;
    return sign_bit | result;
}

/// fcvtmod.w.d (Zfa): the double truncated to an integer and reduced modulo
/// 2^32, sign-extended. NaNs and infinities give zero. Invalid if the
/// truncated value does not fit in 32 signed bits, inexact if it fits and
/// was not an integer.
constexpr u64 to_integer_modular(u64 bits, u32& flags) noexcept {
    if (is_nan(bits) || is_infinite(bits)) {
        flags |= flag::invalid;
        return 0;
    }
    if (is_zero(bits)) {
        return 0;
    }
    const bool negative = sign(bits);
    const int exponent = static_cast<int>((bits >> 52) & 0x7ff) - 1023;
    if (exponent < 0) {
        flags |= flag::inexact; // includes the subnormals
        return 0;
    }
    const u64 significand = (bits & 0x000f'ffff'ffff'ffffu) | (u64{1} << 52);
    u64 magnitude = 0;
    bool inexact = false;
    if (exponent <= 52) {
        const unsigned shift = static_cast<unsigned>(52 - exponent);
        magnitude = significand >> shift;
        inexact = (significand & ((u64{1} << shift) - 1)) != 0;
    } else if (exponent - 52 < 64) {
        magnitude = significand << (exponent - 52);
    }
    const bool fits = exponent < 31 || (negative && exponent == 31 && magnitude == 0x8000'0000u);
    if (!fits) {
        flags |= flag::invalid;
    } else if (inexact) {
        flags |= flag::inexact;
    }
    return sext32(negative ? u64{0} - magnitude : magnitude);
}

/// fminm and fmaxm (Zfa): as fmin and fmax, except that a NaN operand makes
/// the result the canonical NaN.
template <typename Bits>
constexpr Bits min_max_nan(Bits a, Bits b, bool want_max, u32& flags) noexcept {
    const Bits result = min_max(a, b, want_max, flags);
    return is_nan(a) || is_nan(b) ? canonical_nan(a) : result;
}

/// fleq and fltq (Zfa): as fle and flt, except that only a signalling NaN is
/// invalid.
template <typename Bits>
inline bool compare_quiet(Bits a, Bits b, unsigned kind, u32& flags) noexcept {
    if (is_nan(a) || is_nan(b)) {
        flags |= is_signalling(a) || is_signalling(b) ? flag::invalid : 0;
        return false;
    }
    u32 none = 0;
    return compare(a, b, kind, none);
}

/// The constant fli loads for index 0 to 31 (Zfa), as a double. Index 1 is
/// the smallest normal number of the destination format, which the caller
/// supplies instead.
constexpr u64 load_immediate(u32 index) noexcept {
    constexpr u64 table[32] = {
        0xbff0'0000'0000'0000u, // -1.0
        0,                      // the smallest normal number
        0x3ef0'0000'0000'0000u, // 2^-16
        0x3f00'0000'0000'0000u, // 2^-15
        0x3f70'0000'0000'0000u, // 2^-8
        0x3f80'0000'0000'0000u, // 2^-7
        0x3fb0'0000'0000'0000u, // 0.0625
        0x3fc0'0000'0000'0000u, // 0.125
        0x3fd0'0000'0000'0000u, // 0.25
        0x3fd4'0000'0000'0000u, // 0.3125
        0x3fd8'0000'0000'0000u, // 0.375
        0x3fdc'0000'0000'0000u, // 0.4375
        0x3fe0'0000'0000'0000u, // 0.5
        0x3fe4'0000'0000'0000u, // 0.625
        0x3fe8'0000'0000'0000u, // 0.75
        0x3fec'0000'0000'0000u, // 0.875
        0x3ff0'0000'0000'0000u, // 1.0
        0x3ff4'0000'0000'0000u, // 1.25
        0x3ff8'0000'0000'0000u, // 1.5
        0x3ffc'0000'0000'0000u, // 1.75
        0x4000'0000'0000'0000u, // 2.0
        0x4004'0000'0000'0000u, // 2.5
        0x4008'0000'0000'0000u, // 3.0
        0x4010'0000'0000'0000u, // 4.0
        0x4020'0000'0000'0000u, // 8.0
        0x4030'0000'0000'0000u, // 16.0
        0x4060'0000'0000'0000u, // 128.0
        0x4070'0000'0000'0000u, // 256.0
        0x40e0'0000'0000'0000u, // 2^15
        0x40f0'0000'0000'0000u, // 2^16
        0x7ff0'0000'0000'0000u, // infinity
        canonical_nan64,
    };
    return table[index & 31];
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
