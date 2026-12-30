#pragma once

#include <array>
#include <cstddef>

#include "core/bits.hpp"

namespace mym {

/// SHA-256 (FIPS 180-4), for the digest by which a snapshot knows a disk
/// file again (INT-SNAP-006, IMP-DISK-006). Bytes are added in as many
/// pieces as they come in.
class Sha256 {
public:
    using Value = std::array<u8, 32>;

    void add(const u8* bytes, std::size_t count) noexcept;
    /// The digest of everything added. Nothing may be added afterwards.
    Value finish() noexcept;

private:
    void block(const u8* bytes) noexcept;

    u32 state_[8] = {0x6a09'e667, 0xbb67'ae85, 0x3c6e'f372, 0xa54f'f53a,
                     0x510e'527f, 0x9b05'688c, 0x1f83'd9ab, 0x5be0'cd19};
    u8 pending_[64] = {};
    std::size_t pending_count_ = 0;
    u64 length_ = 0;
};

} // namespace mym
