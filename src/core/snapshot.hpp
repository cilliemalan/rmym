#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "core/bits.hpp"
#include "core/error.hpp"

/// The snapshot format (IMP-SNAP-001): a header, then tagged sections, each
/// with its size, in a fixed order, ending with an end section. Every field
/// is little-endian and of a fixed width.
///
///   header                           section
///   8 bytes  "mymsnap", NUL          u32  tag
///   u32      format version          u32  zero
///   u32      mym version that        u64  size of what follows
///            wrote it                ...  the section's fields
///
/// A snapshot is untrusted input (INT-SNAP-004). Nothing is read from one
/// but through SnapshotReader, which checks every read against the section
/// it is in, and whoever reads a field checks its value before using it.
namespace mym::snapshot {

inline constexpr u8 magic[8] = {'m', 'y', 'm', 's', 'n', 'a', 'p', 0};
/// Changes whenever the layout of a section does. A reader refuses any
/// other (INT-SNAP-002).
inline constexpr u32 format_version = 2;

constexpr u32 tag(char a, char b, char c, char d) noexcept {
    return static_cast<u32>(static_cast<u8>(a)) | static_cast<u32>(static_cast<u8>(b)) << 8 |
           static_cast<u32>(static_cast<u8>(c)) << 16 | static_cast<u32>(static_cast<u8>(d)) << 24;
}

// The sections, in the order they come. There is one `hart` for each hart,
// a `virtio` for each slot that holds a device, in the order of the slots,
// and a `ram` for each run of pages that hold anything.
inline constexpr u32 configuration = tag('C', 'O', 'N', 'F');
inline constexpr u32 machine = tag('M', 'A', 'C', 'H');
inline constexpr u32 hart = tag('H', 'A', 'R', 'T');
inline constexpr u32 plic = tag('P', 'L', 'I', 'C');
inline constexpr u32 uart = tag('U', 'A', 'R', 'T');
inline constexpr u32 power = tag('P', 'O', 'W', 'R');
inline constexpr u32 virtio = tag('V', 'I', 'R', 'T');
inline constexpr u32 ram = tag('R', 'A', 'M', ' ');
inline constexpr u32 end = tag('E', 'N', 'D', ' ');

inline constexpr std::size_t header_size = 16;
inline constexpr std::size_t section_header_size = 16;

/// Throws what a reader throws for a snapshot it cannot accept.
[[noreturn]] inline void refuse(const char* why) {
    throw Error(ErrorCode::invalid_snapshot, why);
}

/// Refuses the snapshot unless `condition` holds.
inline void require(bool condition, const char* why) {
    if (!condition) {
        refuse(why);
    }
}

} // namespace mym::snapshot

namespace mym {

/// Appends the sections of a snapshot to a vector.
class SnapshotWriter {
public:
    explicit SnapshotWriter(std::vector<u8>& out) noexcept : out_(out) {}

    void byte(u8 value) { out_.push_back(value); }
    void flag(bool value) { out_.push_back(value ? 1 : 0); }
    void word(u32 value) { put(value); }
    void quad(u64 value) { put(value); }
    void bytes(std::span<const u8> data) { out_.insert(out_.end(), data.begin(), data.end()); }
    /// Bytes preceded by how many there are.
    void counted(std::span<const u8> data) {
        quad(data.size());
        bytes(data);
    }

    /// Starts a section. Everything written until end_section is in it.
    void begin_section(u32 tag) {
        word(tag);
        word(0);
        quad(0);
        section_start_ = out_.size();
    }
    void end_section() {
        store_le<u64>(out_.data() + section_start_ - 8, out_.size() - section_start_);
    }

private:
    template <typename T>
    void put(T value) {
        u8 raw[sizeof(T)];
        store_le(raw, value);
        out_.insert(out_.end(), raw, raw + sizeof(T));
    }

    std::vector<u8>& out_;
    std::size_t section_start_ = 0;
};

/// Reads the fields of a snapshot, or of one section of it, in order. A read
/// past the end refuses the snapshot: nothing is ever read out of bounds.
class SnapshotReader {
public:
    explicit SnapshotReader(std::span<const u8> data) noexcept : rest_(data) {}

    u8 byte() { return take(1)[0]; }
    /// A byte that must be 0 or 1.
    bool flag() {
        const u8 value = byte();
        snapshot::require(value <= 1, "a flag is neither set nor clear");
        return value != 0;
    }
    u32 word() { return load_le<u32>(take(4).data()); }
    u64 quad() { return load_le<u64>(take(8).data()); }
    std::span<const u8> bytes(u64 count) { return take(count); }
    /// Bytes preceded by how many there are.
    std::span<const u8> counted() { return take(quad()); }

    std::size_t remaining() const noexcept { return rest_.size(); }

    /// The next section, which must have the given tag: a reader of what it
    /// holds. All of it must be read: see done().
    SnapshotReader section(u32 tag) {
        snapshot::require(peek_tag() == tag, "a section is missing or out of place");
        take(8);
        return SnapshotReader(take(quad()));
    }

    /// The tag of the next section, without reading it.
    u32 peek_tag() const {
        snapshot::require(rest_.size() >= snapshot::section_header_size, "a section is cut short");
        return load_le<u32>(rest_.data());
    }

    /// Refuses the snapshot if anything is left unread: a section longer
    /// than its fields is not one this reader understands.
    void done() const { snapshot::require(rest_.empty(), "a section is longer than it should be"); }

private:
    std::span<const u8> take(u64 count) {
        snapshot::require(count <= rest_.size(), "the snapshot is cut short");
        const std::span<const u8> taken = rest_.first(static_cast<std::size_t>(count));
        rest_ = rest_.subspan(static_cast<std::size_t>(count));
        return taken;
    }

    std::span<const u8> rest_;
};

} // namespace mym
