#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace mym {

/// SHA-256 (FIPS 180-4): the digest by which a snapshot knows a disk file
/// again (INT-SNAP-006, IMP-DISK-006), and by which a container image names
/// its parts (INT-CTR-002). Bytes are added in as many pieces as they come
/// in. It depends on nothing, so that the core and the command line, which
/// share no other code, can both be built with it.
class Sha256 {
public:
    using u8 = std::uint8_t;
    using u32 = std::uint32_t;
    using u64 = std::uint64_t;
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
