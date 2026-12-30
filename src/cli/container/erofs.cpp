#include "erofs.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_map>

namespace mymcli::container {

using namespace erofs;

namespace {

// The layout of the file system, as written here:
//
//   block 0      1024 bytes of nothing, the superblock, and the first inodes
//   ...          the rest of the inodes, each with its extended attributes
//   then         the blocks of every directory, symbolic link and file
//
// Every inode is of the extended form, 64 bytes, and of the plain layout:
// its data is whole blocks, one after another, from the block it names.
// Nothing is compressed, shared or put inline, which costs space and buys a
// layout simple enough to write the same way every time.

constexpr std::uint16_t format_extended_plain = 1; // version 1, data layout 0
constexpr std::uint32_t feature_compat_mtime = 2;
constexpr std::uint32_t no_block = 0xffff'ffff;
/// The first inode is where mkfs.erofs puts its own: straight after the
/// superblock, so that none is numbered 0, which some software takes to
/// mean no file.
constexpr std::uint64_t first_inode_offset = super_offset + super_size;

constexpr std::uint32_t mode_fifo = 0010000;
constexpr std::uint32_t mode_directory = 0040000;
constexpr std::uint32_t mode_file = 0100000;
constexpr std::uint32_t mode_link = 0120000;

// The kinds of file a directory entry names.
constexpr std::uint8_t type_file = 1;
constexpr std::uint8_t type_directory = 2;
constexpr std::uint8_t type_fifo = 5;
constexpr std::uint8_t type_link = 7;

template <typename T>
void put(std::uint8_t* at, T value) noexcept {
    for (std::size_t index = 0; index < sizeof(T); ++index) {
        at[index] = static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> (8 * index));
    }
}

constexpr std::uint64_t round_up(std::uint64_t value, std::uint64_t to) noexcept {
    return (value + to - 1) / to * to;
}

struct Inode {
    const Node* node = nullptr;
    std::uint64_t parent = 0;
    /// What is in a directory: the inodes of its children, by name.
    std::vector<std::pair<std::string, std::uint64_t>> entries;
    Bytes xattrs;
    std::uint32_t links = 0;
    std::uint64_t offset = 0;
    std::uint64_t data_size = 0;
    std::uint32_t data_block = no_block;

    std::uint64_t nid() const noexcept { return offset / slot_size; }
};

/// The extended attributes of a node as an inode carries them: a header of
/// twelve bytes and then each attribute, its name without the prefix that
/// its index stands for. An attribute EROFS has no index for is left out.
/// Empty if there are none.
Bytes encode_xattrs(const Node& node) {
    struct Prefix {
        std::string_view text;
        std::uint8_t index;
        bool whole;
    };
    static constexpr Prefix prefixes[] = {
        {"user.", 1, false},
        {"system.posix_acl_access", 2, true},
        {"system.posix_acl_default", 3, true},
        {"trusted.", 4, false},
        {"security.", 6, false},
    };
    Bytes out;
    for (const auto& [name, value] : node.xattrs) {
        for (const Prefix& prefix : prefixes) {
            const bool matches = prefix.whole
                                     ? name == prefix.text
                                     : name.size() > prefix.text.size() &&
                                           name.compare(0, prefix.text.size(), prefix.text) == 0;
            if (!matches) {
                continue;
            }
            const std::string_view rest = std::string_view(name).substr(prefix.text.size());
            if (rest.size() > 255 || value.size() > 0xffff) {
                break; // more than an attribute can be
            }
            if (out.empty()) {
                out.resize(12); // the header: no filter, nothing shared
            }
            const std::size_t at = out.size();
            out.resize(at + round_up(4 + rest.size() + value.size(), 4));
            out[at] = static_cast<std::uint8_t>(rest.size());
            out[at + 1] = prefix.index;
            put<std::uint16_t>(out.data() + at + 2, static_cast<std::uint16_t>(value.size()));
            std::memcpy(out.data() + at + 4, rest.data(), rest.size());
            if (!value.empty()) {
                std::memcpy(out.data() + at + 4 + rest.size(), value.data(), value.size());
            }
            break;
        }
    }
    // How long they are is said in units of four bytes, in sixteen bits.
    if (out.size() > 12 + 4 * std::size_t{0xfffe}) {
        throw Failure("a file of the image has more extended attributes than EROFS holds");
    }
    return out;
}

/// How a directory's entries are divided among blocks: each block holds as
/// many, in order, as fit with their names. Returns how many go in each.
std::vector<std::size_t> divide(const std::vector<std::pair<std::string, std::uint64_t>>& entries) {
    std::vector<std::size_t> counts;
    std::size_t count = 0;
    std::size_t used = 0;
    for (const auto& [name, inode] : entries) {
        const std::size_t needed = dirent_size + name.size();
        if (count != 0 && used + needed > block_size) {
            counts.push_back(count);
            count = 0;
            used = 0;
        }
        ++count;
        used += needed;
    }
    if (count != 0) {
        counts.push_back(count);
    }
    return counts;
}

/// The size of a directory's data: every block full but the last.
std::uint64_t directory_size(const std::vector<std::pair<std::string, std::uint64_t>>& entries) {
    const std::vector<std::size_t> counts = divide(entries);
    std::size_t last = 0;
    std::size_t at = entries.size();
    for (std::size_t index = 0; index < counts.back(); ++index) {
        last += dirent_size + entries[--at].first.size();
    }
    return (counts.size() - 1) * std::uint64_t{block_size} + last;
}

std::uint8_t type_of(const Node& node) noexcept {
    switch (node.kind) {
    case Node::Kind::directory:
        return type_directory;
    case Node::Kind::file:
        return type_file;
    case Node::Kind::symbolic_link:
        return type_link;
    case Node::Kind::fifo:
        return type_fifo;
    }
    return type_file;
}

std::uint32_t mode_of(const Node& node) noexcept {
    switch (node.kind) {
    case Node::Kind::directory:
        return mode_directory | node.mode;
    case Node::Kind::file:
        return mode_file | node.mode;
    case Node::Kind::symbolic_link:
        return mode_link | 0777;
    case Node::Kind::fifo:
        return mode_fifo | node.mode;
    }
    return node.mode;
}

} // namespace

Plan write_erofs(const Node& root, const std::array<std::uint8_t, 16>& uuid, std::uint64_t max_size,
                 Output& out) {
    // Every file of the tree, each once however many names it has, a
    // directory before what is in it.
    std::vector<Inode> inodes;
    std::unordered_map<const Node*, std::uint64_t> seen;
    inodes.push_back(Inode{&root, 0, {}, {}, 0, 0, 0, no_block});
    seen.emplace(&root, 0);
    for (std::uint64_t index = 0; index < inodes.size(); ++index) {
        const Node& node = *inodes[index].node;
        if (node.kind != Node::Kind::directory) {
            continue;
        }
        inodes[index].links = 2;
        std::vector<std::pair<std::string, std::uint64_t>> entries;
        entries.emplace_back(".", index);
        entries.emplace_back("..", inodes[index].parent);
        for (const auto& [name, child] : node.children) {
            const auto [found, added] = seen.emplace(child.get(), inodes.size());
            if (added) {
                Inode inode;
                inode.node = child.get();
                inode.parent = index;
                inodes.push_back(std::move(inode));
            }
            ++inodes[found->second].links;
            if (child->kind == Node::Kind::directory) {
                ++inodes[index].links;
                --inodes[found->second].links; // its own `.` and its name are its two
            }
            entries.emplace_back(name, found->second);
        }
        // In the order of the names' bytes, `.` and `..` among them, which
        // is how the entries of a directory are searched.
        std::sort(entries.begin(), entries.end());
        inodes[index].entries = std::move(entries);
    }

    // Where each inode goes. One never crosses from a block into the next
    // unless it is longer than a block, and then it begins one.
    std::uint64_t offset = first_inode_offset;
    for (Inode& inode : inodes) {
        inode.xattrs = encode_xattrs(*inode.node);
        const std::uint64_t size = inode_size + inode.xattrs.size();
        offset = round_up(offset, slot_size);
        if (offset % block_size + std::min<std::uint64_t>(size, block_size) > block_size) {
            offset = round_up(offset, block_size);
        }
        inode.offset = offset;
        offset += size;
    }
    const std::uint64_t metadata_size = round_up(offset, block_size);

    // Where the data of each goes, after the inodes.
    Plan plan;
    std::uint64_t block = metadata_size / block_size;
    for (Inode& inode : inodes) {
        switch (inode.node->kind) {
        case Node::Kind::directory:
            inode.data_size = directory_size(inode.entries);
            break;
        case Node::Kind::file:
            inode.data_size = inode.node->size;
            break;
        case Node::Kind::symbolic_link:
            inode.data_size = inode.node->target.size();
            break;
        case Node::Kind::fifo:
            break;
        }
        if (inode.data_size == 0) {
            continue;
        }
        const std::uint64_t blocks = round_up(inode.data_size, block_size) / block_size;
        if (blocks > max_size / block_size || block > max_size / block_size - blocks) {
            throw Failure("the image is larger than a root disk may be");
        }
        inode.data_block = static_cast<std::uint32_t>(block);
        if (inode.node->kind == Node::Kind::file) {
            plan.files.push_back(
                Extent{inode.node->layer, inode.node->entry, block * block_size, inode.data_size});
        }
        block += blocks;
    }
    if (block >= no_block || block * block_size > max_size) {
        throw Failure("the image is larger than a root disk may be");
    }
    plan.size = block * block_size;

    // The superblock and the inodes. Each is made apart and then put in its
    // place, which is checked to be one.
    Bytes metadata(static_cast<std::size_t>(metadata_size));
    const auto put_at = [&metadata](std::uint64_t at, const std::uint8_t* bytes,
                                    std::size_t count) {
        if (at > metadata.size() || count > metadata.size() - at) {
            throw Failure("the root disk's metadata was laid out wrongly");
        }
        std::copy_n(bytes, count, metadata.begin() + static_cast<std::ptrdiff_t>(at));
    };
    std::array<std::uint8_t, super_size> super{};
    put<std::uint32_t>(super.data(), magic);
    put<std::uint32_t>(super.data() + 8, feature_compat_mtime);
    super[12] = 12; // a block is 2^12 bytes
    put<std::uint16_t>(super.data() + 14, static_cast<std::uint16_t>(inodes[0].nid()));
    put<std::uint64_t>(super.data() + 16, inodes.size());
    put<std::uint32_t>(super.data() + 36, static_cast<std::uint32_t>(block));
    // The inodes are counted from the start, block 0, and there are no
    // shared attributes for the block after them to hold.
    std::copy(uuid.begin(), uuid.end(), super.begin() + 48);
    std::copy_n("mym", 3, super.begin() + 64);
    put_at(super_offset, super.data(), super.size());

    for (std::uint64_t index = 0; index < inodes.size(); ++index) {
        const Inode& inode = inodes[index];
        std::array<std::uint8_t, inode_size> core{};
        std::uint8_t* const at = core.data();
        put<std::uint16_t>(at, format_extended_plain);
        // How long the attributes are: one for the header, and one for
        // each four bytes after it.
        put<std::uint16_t>(at + 2, inode.xattrs.empty() ? std::uint16_t{0}
                                                        : static_cast<std::uint16_t>(
                                                              (inode.xattrs.size() - 12) / 4 + 1));
        put<std::uint16_t>(at + 4, static_cast<std::uint16_t>(mode_of(*inode.node)));
        put<std::uint64_t>(at + 8, inode.data_size);
        put<std::uint32_t>(at + 16, inode.data_block);
        put<std::uint32_t>(at + 20, static_cast<std::uint32_t>(index + 1));
        put<std::uint32_t>(at + 24, inode.node->uid);
        put<std::uint32_t>(at + 28, inode.node->gid);
        put<std::uint64_t>(at + 32, static_cast<std::uint64_t>(inode.node->mtime));
        put<std::uint32_t>(at + 44, inode.links);
        put_at(inode.offset, core.data(), core.size());
        put_at(inode.offset + inode_size, inode.xattrs.data(), inode.xattrs.size());
    }
    out.write(0, metadata.data(), metadata.size());

    // The directories and the symbolic links.
    Bytes data;
    for (const Inode& inode : inodes) {
        if (inode.data_size == 0) {
            continue;
        }
        if (inode.node->kind == Node::Kind::symbolic_link) {
            const std::string& target = inode.node->target;
            out.write(std::uint64_t{inode.data_block} * block_size,
                      reinterpret_cast<const std::uint8_t*>(target.data()), target.size());
            continue;
        }
        if (inode.node->kind != Node::Kind::directory) {
            continue;
        }
        const std::vector<std::size_t> counts = divide(inode.entries);
        data.assign(counts.size() * std::size_t{block_size}, 0);
        std::size_t entry = 0;
        for (std::size_t index = 0; index < counts.size(); ++index) {
            // The entries, and then their names, each where its entry says.
            std::uint8_t* const start = data.data() + index * block_size;
            std::size_t name_offset = counts[index] * dirent_size;
            for (std::size_t place = 0; place < counts[index]; ++place, ++entry) {
                const auto& [name, child] = inode.entries[entry];
                std::uint8_t* const at = start + place * dirent_size;
                put<std::uint64_t>(at, inodes[child].nid());
                put<std::uint16_t>(at + 8, static_cast<std::uint16_t>(name_offset));
                at[10] = type_of(*inodes[child].node);
                std::memcpy(start + name_offset, name.data(), name.size());
                name_offset += name.size();
            }
        }
        out.write(std::uint64_t{inode.data_block} * block_size, data.data(),
                  static_cast<std::size_t>(inode.data_size));
    }
    return plan;
}

} // namespace mymcli::container
