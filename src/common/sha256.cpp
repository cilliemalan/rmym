#include "common/sha256.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace mym {

namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr u32 round_constants[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

constexpr u32 big_endian(const u8* bytes) noexcept {
    return u32{bytes[0]} << 24 | u32{bytes[1]} << 16 | u32{bytes[2]} << 8 | u32{bytes[3]};
}

} // namespace

void Sha256::block(const u8* bytes) noexcept {
    u32 w[64];
    for (std::size_t index = 0; index < 16; ++index) {
        w[index] = big_endian(bytes + 4 * index);
    }
    for (unsigned index = 16; index < 64; ++index) {
        const u32 s0 =
            std::rotr(w[index - 15], 7) ^ std::rotr(w[index - 15], 18) ^ (w[index - 15] >> 3);
        const u32 s1 =
            std::rotr(w[index - 2], 17) ^ std::rotr(w[index - 2], 19) ^ (w[index - 2] >> 10);
        w[index] = w[index - 16] + s0 + w[index - 7] + s1;
    }
    u32 a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    u32 e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (unsigned index = 0; index < 64; ++index) {
        const u32 s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const u32 choice = (e & f) ^ (~e & g);
        const u32 first = h + s1 + choice + round_constants[index] + w[index];
        const u32 s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const u32 majority = (a & b) ^ (a & c) ^ (b & c);
        const u32 second = s0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + second;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::add(const u8* bytes, std::size_t count) noexcept {
    length_ += count;
    if (pending_count_ != 0) {
        const std::size_t take = std::min(count, sizeof(pending_) - pending_count_);
        std::memcpy(pending_ + pending_count_, bytes, take);
        pending_count_ += take;
        bytes += take;
        count -= take;
        if (pending_count_ < sizeof(pending_)) {
            return;
        }
        block(pending_);
        pending_count_ = 0;
    }
    for (; count >= sizeof(pending_); bytes += sizeof(pending_), count -= sizeof(pending_)) {
        block(bytes);
    }
    std::memcpy(pending_, bytes, count);
    pending_count_ = count;
}

Sha256::Value Sha256::finish() noexcept {
    // A one bit, zeroes to eight bytes short of a block, and the length in
    // bits, big-endian.
    const u64 bits = length_ * 8;
    const u8 one = 0x80;
    add(&one, 1);
    const u8 zeroes[64] = {};
    add(zeroes, (sizeof(pending_) + 56 - pending_count_) % sizeof(pending_));
    u8 length[8];
    for (unsigned index = 0; index < 8; ++index) {
        length[index] = static_cast<u8>(bits >> (56 - 8 * index));
    }
    add(length, sizeof(length));
    Value value{};
    for (unsigned index = 0; index < 8; ++index) {
        for (unsigned byte = 0; byte < 4; ++byte) {
            value[4 * index + byte] = static_cast<u8>(state_[index] >> (24 - 8 * byte));
        }
    }
    return value;
}

} // namespace mym
