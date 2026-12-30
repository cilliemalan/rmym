#pragma once

// A writer of EROFS file systems, uncompressed: what a root disk is
// (INT-CTR-003). It is mym's own (IMP-CTR-001). It writes everything of a
// file system but the bytes of its files, and says where those go.

#include "common.hpp"
#include "tree.hpp"

#include <array>

namespace mymcli::container {

namespace erofs {

inline constexpr std::uint32_t block_size = 4096;
inline constexpr std::uint32_t magic = 0xe0f5'e1e2;
/// Where the superblock is, and how long.
inline constexpr std::uint32_t super_offset = 1024;
inline constexpr std::uint32_t super_size = 128;
/// An inode's place is counted in slots of this size.
inline constexpr std::uint32_t slot_size = 32;
inline constexpr std::uint32_t inode_size = 64;
inline constexpr std::uint32_t dirent_size = 12;

} // namespace erofs

/// Somewhere a file system is written to, at any offset in any order.
class Output {
public:
    Output() = default;
    virtual ~Output() = default;
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    virtual void write(std::uint64_t offset, const std::uint8_t* bytes, std::size_t count) = 0;
};

/// Where the bytes of one file go: the file is entry `entry` of layer
/// `layer`, and its `size` bytes belong at `offset`.
struct Extent {
    std::uint32_t layer = 0;
    std::uint64_t entry = 0;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};

struct Plan {
    /// The size of the file system: whole blocks.
    std::uint64_t size = 0;
    std::vector<Extent> files;
};

/// Writes the file system of a tree, all but the bytes of its files, which
/// the plan it returns places. What it writes depends on the tree and the
/// identifier alone (IMP-CTR-003). Throws Failure for a tree no EROFS file
/// system of at most `max_size` bytes can hold.
Plan write_erofs(const Node& root, const std::array<std::uint8_t, 16>& uuid, std::uint64_t max_size,
                 Output& out);

} // namespace mymcli::container
