#pragma once

#include <cstddef>

#include "core/bits.hpp"

namespace mym {

/// A 64-bit digest of a sequence of values: the same sequence gives the same
/// digest on every host. It is for telling two machine states apart
/// (VER-TIER-001), not for security: nothing depends on it being hard to
/// find two sequences with one digest.
class Digest {
public:
    constexpr void add(u64 value) noexcept {
        state_ = (state_ ^ value) * 0x9e37'79b9'7f4a'7c15u;
        state_ ^= state_ >> 32;
    }

    /// Adds bytes, eight at a time as little-endian values. The count is not
    /// added: add it too where sequences of different lengths must differ.
    void add(const u8* bytes, std::size_t count) noexcept {
        std::size_t index = 0;
        for (; index + 8 <= count; index += 8) {
            add(load_le<u64>(bytes + index));
        }
        if (index < count) {
            u64 last = 0;
            for (std::size_t shift = 0; index < count; ++index, shift += 8) {
                last |= u64{bytes[index]} << shift;
            }
            add(last);
        }
    }

    constexpr u64 value() const noexcept {
        u64 result = state_;
        result ^= result >> 29;
        result *= 0xbf58'476d'1ce4'e5b9u;
        result ^= result >> 32;
        return result;
    }

private:
    u64 state_ = 0x6a09'e667'f3bc'c908u;
};

} // namespace mym
