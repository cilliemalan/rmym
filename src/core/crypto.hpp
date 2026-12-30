#pragma once

#include <array>
#include <bit>

#include "core/bits.hpp"

/// The scalar cryptography instructions' arithmetic (Zknd, Zkne, Zknh, Zbkb,
/// Zbkx), as pure functions of register values. The AES state is two
/// registers, column-major: the low register holds columns 0 and 1.
namespace mym::crypto {

namespace detail {

/// Multiplication by x in GF(2^8) modulo the AES polynomial.
constexpr u8 xtime(u8 v) noexcept {
    return static_cast<u8>((v << 1) ^ ((v & 0x80) != 0 ? 0x1b : 0));
}

constexpr u8 gf_multiply(u8 a, u8 b) noexcept {
    u8 product = 0;
    for (; b != 0; b >>= 1, a = xtime(a)) {
        product ^= (b & 1) != 0 ? a : u8{0};
    }
    return product;
}

constexpr std::array<u8, 256> make_sbox() noexcept {
    std::array<u8, 256> box{};
    // 3 generates the multiplicative group, so `p` takes every value but zero
    // while `q` follows it as its inverse. Searching for each inverse instead
    // takes more steps than MSVC allows a constant expression.
    u8 p = 1;
    u8 q = 1;
    do {
        p = static_cast<u8>(p ^ xtime(p)); // times 3
        q = static_cast<u8>(q ^ (q << 1)); // divided by 3
        q = static_cast<u8>(q ^ (q << 2));
        q = static_cast<u8>(q ^ (q << 4));
        q = static_cast<u8>(q ^ ((q & 0x80) != 0 ? 0x09 : 0));
        // The affine transformation of the inverse.
        u8 result = 0x63;
        for (int rotation = 0; rotation < 5; ++rotation) {
            result ^= std::rotl(q, rotation);
        }
        box[p] = result;
    } while (p != 1);
    box[0] = 0x63; // zero has no inverse and maps as if it were its own
    return box;
}

constexpr std::array<u8, 256> invert(const std::array<u8, 256>& box) noexcept {
    std::array<u8, 256> inverse{};
    for (unsigned value = 0; value < 256; ++value) {
        inverse[box[value]] = static_cast<u8>(value);
    }
    return inverse;
}

inline constexpr std::array<u8, 256> sbox = make_sbox();
inline constexpr std::array<u8, 256> inverse_sbox = invert(sbox);

constexpr u64 byte_of(u64 v, unsigned index) noexcept {
    return (v >> (8 * index)) & 0xff;
}

constexpr u64 substitute(u64 v, const std::array<u8, 256>& box) noexcept {
    u64 result = 0;
    for (unsigned index = 0; index < 8; ++index) {
        result |= u64{box[byte_of(v, index)]} << (8 * index);
    }
    return result;
}

/// The low two columns of the state after ShiftRows.
constexpr u64 shift_rows(u64 low, u64 high) noexcept {
    return byte_of(low, 0) | (byte_of(low, 5) << 8) | (byte_of(high, 2) << 16) |
           (byte_of(high, 7) << 24) | (byte_of(low, 4) << 32) | (byte_of(high, 1) << 40) |
           (byte_of(high, 6) << 48) | (byte_of(low, 3) << 56);
}

/// The low two columns of the state after InvShiftRows.
constexpr u64 inverse_shift_rows(u64 low, u64 high) noexcept {
    return byte_of(low, 0) | (byte_of(high, 5) << 8) | (byte_of(high, 2) << 16) |
           (byte_of(low, 7) << 24) | (byte_of(low, 4) << 32) | (byte_of(low, 1) << 40) |
           (byte_of(high, 6) << 48) | (byte_of(high, 3) << 56);
}

/// One column multiplied by the circulant matrix with first row c0..c3.
constexpr u32 mix_column(u32 column, u8 c0, u8 c1, u8 c2, u8 c3) noexcept {
    const u8 coefficients[4] = {c0, c1, c2, c3};
    u32 result = 0;
    for (unsigned row = 0; row < 4; ++row) {
        u8 byte = 0;
        for (unsigned index = 0; index < 4; ++index) {
            byte ^= gf_multiply(static_cast<u8>(column >> (8 * index)),
                                coefficients[(index + 4 - row) % 4]);
        }
        result |= u32{byte} << (8 * row);
    }
    return result;
}

constexpr u64 mix_columns(u64 v, u8 c0, u8 c1, u8 c2, u8 c3) noexcept {
    return u64{mix_column(static_cast<u32>(v), c0, c1, c2, c3)} |
           (u64{mix_column(static_cast<u32>(v >> 32), c0, c1, c2, c3)} << 32);
}

constexpr u64 mix_forward(u64 v) noexcept {
    return mix_columns(v, 2, 3, 1, 1);
}
constexpr u64 mix_inverse(u64 v) noexcept {
    return mix_columns(v, 14, 11, 13, 9);
}

} // namespace detail

constexpr u64 aes64es(u64 rs1, u64 rs2) noexcept {
    return detail::substitute(detail::shift_rows(rs1, rs2), detail::sbox);
}
constexpr u64 aes64esm(u64 rs1, u64 rs2) noexcept {
    return detail::mix_forward(aes64es(rs1, rs2));
}
constexpr u64 aes64ds(u64 rs1, u64 rs2) noexcept {
    return detail::substitute(detail::inverse_shift_rows(rs1, rs2), detail::inverse_sbox);
}
constexpr u64 aes64dsm(u64 rs1, u64 rs2) noexcept {
    return detail::mix_inverse(aes64ds(rs1, rs2));
}
constexpr u64 aes64im(u64 rs1) noexcept {
    return detail::mix_inverse(rs1);
}

/// `round` is 0 to 10; the caller has checked.
constexpr u64 aes64ks1i(u64 rs1, u32 round) noexcept {
    constexpr u8 constants[11] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36, 0};
    const u32 word = static_cast<u32>(rs1 >> 32);
    const u32 rotated = round == 10 ? word : std::rotr(word, 8);
    const u32 result =
        static_cast<u32>(detail::substitute(rotated, detail::sbox)) ^ constants[round];
    return (u64{result} << 32) | result;
}

constexpr u64 aes64ks2(u64 rs1, u64 rs2) noexcept {
    const u32 low = static_cast<u32>(rs1 >> 32) ^ static_cast<u32>(rs2);
    const u32 high = low ^ static_cast<u32>(rs2 >> 32);
    return (u64{high} << 32) | low;
}

constexpr u64 sha256(u64 v, int a, int b, int shift_or_c, bool is_sum) noexcept {
    const u32 w = static_cast<u32>(v);
    const u32 last = is_sum ? std::rotr(w, shift_or_c) : w >> shift_or_c;
    return sext32(std::rotr(w, a) ^ std::rotr(w, b) ^ last);
}
constexpr u64 sha256sum0(u64 v) noexcept {
    return sha256(v, 2, 13, 22, true);
}
constexpr u64 sha256sum1(u64 v) noexcept {
    return sha256(v, 6, 11, 25, true);
}
constexpr u64 sha256sig0(u64 v) noexcept {
    return sha256(v, 7, 18, 3, false);
}
constexpr u64 sha256sig1(u64 v) noexcept {
    return sha256(v, 17, 19, 10, false);
}
constexpr u64 sha512sum0(u64 v) noexcept {
    return std::rotr(v, 28) ^ std::rotr(v, 34) ^ std::rotr(v, 39);
}
constexpr u64 sha512sum1(u64 v) noexcept {
    return std::rotr(v, 14) ^ std::rotr(v, 18) ^ std::rotr(v, 41);
}
constexpr u64 sha512sig0(u64 v) noexcept {
    return std::rotr(v, 1) ^ std::rotr(v, 8) ^ (v >> 7);
}
constexpr u64 sha512sig1(u64 v) noexcept {
    return std::rotr(v, 19) ^ std::rotr(v, 61) ^ (v >> 6);
}

/// brev8: reverses the bits within each byte.
constexpr u64 reverse_bits_in_bytes(u64 v) noexcept {
    v = ((v & 0x5555'5555'5555'5555u) << 1) | ((v >> 1) & 0x5555'5555'5555'5555u);
    v = ((v & 0x3333'3333'3333'3333u) << 2) | ((v >> 2) & 0x3333'3333'3333'3333u);
    return ((v & 0x0f0f'0f0f'0f0f'0f0fu) << 4) | ((v >> 4) & 0x0f0f'0f0f'0f0f'0f0fu);
}

/// xperm4 and xperm8: each `width`-bit element of `indices` selects an
/// element of `table`, or zero if it is out of range.
constexpr u64 permute(u64 table, u64 indices, unsigned width) noexcept {
    const u64 element_mask = (u64{1} << width) - 1;
    u64 result = 0;
    for (unsigned shift = 0; shift < 64; shift += width) {
        const u64 index = (indices >> shift) & element_mask;
        if (index < 64 / width) {
            result |= ((table >> (index * width)) & element_mask) << shift;
        }
    }
    return result;
}

} // namespace mym::crypto
