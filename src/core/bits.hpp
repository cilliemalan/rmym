#pragma once

#include <bit>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace mym {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;

// Guest memory is little-endian and is read and written with host loads and
// stores. Every supported host is little-endian.
static_assert(std::endian::native == std::endian::little, "mym needs a little-endian host");

/// Sign-extends the low `width` bits of `value`. `width` is 1 to 64.
constexpr u64 sext(u64 value, unsigned width) noexcept {
    const unsigned shift = 64 - width;
    return static_cast<u64>(static_cast<i64>(value << shift) >> shift);
}

/// Sign-extends the low 32 bits of `value`.
constexpr u64 sext32(u64 value) noexcept {
    return static_cast<u64>(static_cast<i64>(static_cast<i32>(static_cast<u32>(value))));
}

/// Loads a little-endian value from possibly unaligned memory.
template <typename T>
inline T load_le(const void* from) noexcept {
    T value;
    std::memcpy(&value, from, sizeof(T));
    return value;
}

/// Stores a little-endian value to possibly unaligned memory.
template <typename T>
inline void store_le(void* to, T value) noexcept {
    std::memcpy(to, &value, sizeof(T));
}

/// The high 64 bits of the unsigned 128-bit product.
inline u64 mulhu(u64 a, u64 b) noexcept {
#if defined(__SIZEOF_INT128__)
    __extension__ using u128 = unsigned __int128;
    return static_cast<u64>((static_cast<u128>(a) * static_cast<u128>(b)) >> 64);
#elif defined(_MSC_VER)
    return __umulh(a, b);
#else
    const u64 a_lo = a & 0xffffffffu;
    const u64 a_hi = a >> 32;
    const u64 b_lo = b & 0xffffffffu;
    const u64 b_hi = b >> 32;
    const u64 lo_lo = a_lo * b_lo;
    const u64 hi_lo = a_hi * b_lo;
    const u64 lo_hi = a_lo * b_hi;
    const u64 hi_hi = a_hi * b_hi;
    const u64 cross = (lo_lo >> 32) + (hi_lo & 0xffffffffu) + lo_hi;
    return hi_hi + (hi_lo >> 32) + (cross >> 32);
#endif
}

/// The high 64 bits of the signed 128-bit product.
inline u64 mulh(u64 a, u64 b) noexcept {
    // Correct the unsigned product for each negative operand.
    u64 high = mulhu(a, b);
    if (static_cast<i64>(a) < 0) {
        high -= b;
    }
    if (static_cast<i64>(b) < 0) {
        high -= a;
    }
    return high;
}

/// The high 64 bits of the product of signed `a` and unsigned `b`.
inline u64 mulhsu(u64 a, u64 b) noexcept {
    u64 high = mulhu(a, b);
    if (static_cast<i64>(a) < 0) {
        high -= b;
    }
    return high;
}

} // namespace mym
