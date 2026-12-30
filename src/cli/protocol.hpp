#pragma once

// The control protocol's wire format (INT-PROTO-003): frames, and the
// little-endian fields inside them. Header-only and free of any dependency
// on the machine, so that it can be tested and fuzzed on its own.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace mymcli::protocol {

/// "MYM1", as the bytes of a little-endian 32-bit value.
inline constexpr std::uint32_t magic = 0x314d'594d;
inline constexpr std::uint32_t version = 2;

inline constexpr std::size_t header_size = 12;
/// The longest payload a request may have. An image larger than this is
/// loaded in pieces.
inline constexpr std::uint32_t max_payload = std::uint32_t{256} << 20;
/// The most bytes a request may ask for in one reply.
inline constexpr std::uint32_t max_reply_bytes = std::uint32_t{16} << 20;
/// Set in the flags of every reply. The other flags are zero.
inline constexpr std::uint16_t flag_reply = 1;

/// Message types. Each request has the type of the C API function it stands
/// for; the reply has the same type.
enum class Type : std::uint16_t {
    hello = 1,
    create = 2,
    destroy = 3,
    load_elf = 4,
    load_raw = 5,
    set_entry = 6,
    reset = 7,
    run = 8,
    request_stop = 9,
    uart_write = 10,
    uart_read = 11,
    read_register = 12,
    write_register = 13,
    read_csr = 14,
    write_csr = 15,
    read_memory = 16,
    write_memory = 17,
    translate = 18,
    add_breakpoint = 19,
    remove_breakpoint = 20,
    step = 21,
    set_trace = 22,
    trace_read = 23,
    load_initrd = 24,
    set_command_line = 25,
    load_kernel = 26,
    snapshot = 27,
    snapshot_read = 28,
    restore = 29,
    disk_commit = 30,
    restore_disk = 31,
};

/// The last message type there is.
inline constexpr Type last_type = Type::restore_disk;

struct Header {
    std::uint32_t length = 0;
    std::uint16_t type = 0;
    std::uint16_t flags = 0;
    std::uint32_t sequence = 0;
};

template <typename T>
inline T load(const std::uint8_t* from) noexcept {
    // Every supported host is little-endian, as the core asserts.
    T value;
    std::memcpy(&value, from, sizeof(T));
    return value;
}

template <typename T>
inline void store(std::uint8_t* to, T value) noexcept {
    std::memcpy(to, &value, sizeof(T));
}

inline Header decode_header(const std::uint8_t* bytes) noexcept {
    return Header{load<std::uint32_t>(bytes), load<std::uint16_t>(bytes + 4),
                  load<std::uint16_t>(bytes + 6), load<std::uint32_t>(bytes + 8)};
}

inline void encode_header(const Header& header, std::uint8_t* bytes) noexcept {
    store(bytes, header.length);
    store(bytes + 4, header.type);
    store(bytes + 6, header.flags);
    store(bytes + 8, header.sequence);
}

/// Reads the fields of a payload in order. A read past the end fails and
/// leaves the reader failed; nothing is ever read out of bounds.
class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> payload) noexcept : rest_(payload) {}

    std::uint32_t u32() noexcept { return take<std::uint32_t>(); }
    std::uint64_t u64() noexcept { return take<std::uint64_t>(); }

    /// The next `count` bytes; none, and a failed reader, if there are
    /// fewer.
    std::span<const std::uint8_t> bytes(std::size_t count) noexcept {
        if (rest_.size() < count) {
            ok_ = false;
            rest_ = {};
            return {};
        }
        const std::span<const std::uint8_t> taken = rest_.first(count);
        rest_ = rest_.subspan(count);
        return taken;
    }

    /// Everything not yet read.
    std::span<const std::uint8_t> rest() noexcept {
        const std::span<const std::uint8_t> bytes = rest_;
        rest_ = {};
        return bytes;
    }

    /// Whether every read so far succeeded and nothing is left over.
    bool complete() const noexcept { return ok_ && rest_.empty(); }
    bool ok() const noexcept { return ok_; }

private:
    template <typename T>
    T take() noexcept {
        if (rest_.size() < sizeof(T)) {
            ok_ = false;
            rest_ = {};
            return 0;
        }
        const T value = load<T>(rest_.data());
        rest_ = rest_.subspan(sizeof(T));
        return value;
    }

    std::span<const std::uint8_t> rest_;
    bool ok_ = true;
};

/// Appends fields to a payload.
class Writer {
public:
    explicit Writer(std::vector<std::uint8_t>& out) noexcept : out_(out) {}

    void u32(std::uint32_t value) { put(value); }
    void u64(std::uint64_t value) { put(value); }
    void bytes(const void* data, std::size_t size) {
        const auto* const first = static_cast<const std::uint8_t*>(data);
        out_.insert(out_.end(), first, first + size);
    }

private:
    template <typename T>
    void put(T value) {
        std::uint8_t bytes[sizeof(T)];
        store(bytes, value);
        out_.insert(out_.end(), bytes, bytes + sizeof(T));
    }

    std::vector<std::uint8_t>& out_;
};

} // namespace mymcli::protocol
