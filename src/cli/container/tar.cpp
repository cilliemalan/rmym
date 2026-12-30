#include "tar.hpp"

#include <algorithm>
#include <cstring>
#include <optional>

namespace mymcli::container {

namespace {

constexpr std::size_t block_size = 512;
/// The most a long name or a set of pax records may take. Far more than any
/// name, and little enough to hold.
constexpr std::uint64_t max_extension = 1u << 20;

std::string field(const std::uint8_t* at, std::size_t width) {
    const auto* const text = reinterpret_cast<const char*>(at);
    return {text, static_cast<std::size_t>(std::find(text, text + width, '\0') - text)};
}

/// A number of a header: octal digits, or, with the top bit of the first
/// byte set, the rest as a big-endian binary number, which is how GNU tar
/// writes what octal has no room for.
std::uint64_t number(const std::uint8_t* at, std::size_t width) {
    if ((at[0] & 0x80) != 0) {
        std::uint64_t value = at[0] & 0x7f;
        for (std::size_t index = 1; index < width; ++index) {
            if ((value >> 56) != 0) {
                throw Failure("a number in a tar header is too large");
            }
            value = value << 8 | at[index];
        }
        return value;
    }
    std::uint64_t value = 0;
    std::size_t index = 0;
    while (index < width && at[index] == ' ') {
        ++index;
    }
    for (; index < width && at[index] >= '0' && at[index] <= '7'; ++index) {
        value = value << 3 | static_cast<std::uint64_t>(at[index] - '0');
    }
    for (; index < width; ++index) {
        if (at[index] != ' ' && at[index] != '\0') {
            throw Failure("a number in a tar header is not one");
        }
    }
    return value;
}

std::uint32_t number32(const std::uint8_t* at, std::size_t width) {
    const std::uint64_t value = number(at, width);
    if (value > 0xffff'ffffu) {
        throw Failure("a number in a tar header is too large");
    }
    return static_cast<std::uint32_t>(value);
}

std::optional<std::uint64_t> decimal(std::string_view text) {
    if (text.empty() || text.size() > 19) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(digit - '0');
    }
    return value;
}

/// What pax records say of the entry that follows them.
struct Pax {
    std::optional<std::string> path;
    std::optional<std::string> link;
    std::optional<std::uint64_t> size;
    std::optional<std::uint64_t> uid;
    std::optional<std::uint64_t> gid;
    std::optional<std::int64_t> mtime;
    std::vector<std::pair<std::string, Bytes>> xattrs;
};

/// Reads pax records: each a decimal length, a space, a keyword, '=', a
/// value and a newline, the length being that of all of it.
void read_pax(const Bytes& data, Pax& pax) {
    std::size_t at = 0;
    while (at < data.size()) {
        std::size_t space = at;
        while (space < data.size() && data[space] != ' ') {
            ++space;
        }
        const auto length = decimal({reinterpret_cast<const char*>(data.data()) + at, space - at});
        if (space == data.size() || !length || *length > data.size() - at ||
            *length < space - at + 3 || data[at + static_cast<std::size_t>(*length) - 1] != '\n') {
            throw Failure("a pax header in a tar archive is malformed");
        }
        const std::size_t end = at + static_cast<std::size_t>(*length) - 1;
        const std::string_view record(reinterpret_cast<const char*>(data.data()) + space + 1,
                                      end - space - 1);
        const std::size_t equals = record.find('=');
        if (equals == std::string_view::npos) {
            throw Failure("a pax header in a tar archive is malformed");
        }
        const std::string_view key = record.substr(0, equals);
        const std::string_view value = record.substr(equals + 1);
        constexpr std::string_view xattr = "SCHILY.xattr.";
        if (key == "path") {
            pax.path = std::string(value);
        } else if (key == "linkpath") {
            pax.link = std::string(value);
        } else if (key == "size") {
            pax.size = decimal(value);
        } else if (key == "uid") {
            pax.uid = decimal(value);
        } else if (key == "gid") {
            pax.gid = decimal(value);
        } else if (key == "mtime") {
            // Seconds, perhaps with a fraction, perhaps before 1970.
            const bool negative = !value.empty() && value[0] == '-';
            const std::string_view whole =
                value.substr(negative ? 1 : 0, value.find('.') - (negative ? 1 : 0));
            if (const auto seconds = decimal(whole.substr(0, value.find('.')))) {
                pax.mtime = negative ? -static_cast<std::int64_t>(*seconds)
                                     : static_cast<std::int64_t>(*seconds);
            }
        } else if (key.substr(0, xattr.size()) == xattr && key.size() > xattr.size()) {
            pax.xattrs.emplace_back(std::string(key.substr(xattr.size())),
                                    Bytes(value.begin(), value.end()));
        }
        at = end + 1;
    }
}

} // namespace

/// Reads a header block. False at the end of the archive: a block of zeroes,
/// or no more blocks at all.
bool TarReader::header(std::uint8_t* block) {
    std::size_t have = 0;
    while (have < block_size) {
        const std::size_t got = source_.read(block + have, block_size - have);
        if (got == 0) {
            break;
        }
        have += got;
    }
    offset_ += have;
    if (have == 0) {
        return false;
    }
    if (have != block_size) {
        throw Failure("a tar archive is cut short");
    }
    if (std::all_of(block, block + block_size, [](std::uint8_t byte) { return byte == 0; })) {
        return false;
    }
    // The checksum is the sum of the header's bytes with its own field
    // taken as spaces.
    std::uint32_t sum = 0;
    for (std::size_t index = 0; index < block_size; ++index) {
        sum += index >= 148 && index < 156 ? 0x20u : block[index];
    }
    if (number(block + 148, 8) != sum) {
        throw Failure("a tar header's checksum is wrong");
    }
    return true;
}

/// The data of a header that only extends the one after it.
Bytes TarReader::extension(std::uint64_t size) {
    if (size > max_extension) {
        throw Failure("a name or a pax header in a tar archive is too long");
    }
    Bytes data(static_cast<std::size_t>(size));
    source_.read_exact(data.data(), data.size());
    const std::uint64_t padding = (block_size - size % block_size) % block_size;
    source_.skip(padding);
    offset_ += size + padding;
    return data;
}

void TarReader::finish_entry() {
    source_.skip(left_ + padding_);
    offset_ += left_ + padding_;
    left_ = 0;
    padding_ = 0;
}

bool TarReader::next(TarEntry& entry) {
    finish_entry();
    Pax pax;
    std::optional<std::string> long_name;
    std::optional<std::string> long_link;
    std::uint8_t block[block_size];
    for (;;) {
        if (!header(block)) {
            return false;
        }
        const char type = static_cast<char>(block[156]);
        const std::uint64_t size = number(block + 124, 12);
        if (type == 'x') {
            read_pax(extension(size), pax);
            continue;
        }
        if (type == 'g') {
            extension(size); // for every entry that follows: nothing we keep
            continue;
        }
        if (type == 'L' || type == 'K') {
            const Bytes data = extension(size);
            std::string text(data.begin(), std::find(data.begin(), data.end(), std::uint8_t{0}));
            (type == 'L' ? long_name : long_link) = std::move(text);
            continue;
        }

        entry = TarEntry{};
        switch (type) {
        case '0':
        case '\0':
        case '7':
            entry.kind = TarEntry::Kind::file;
            break;
        case '1':
            entry.kind = TarEntry::Kind::hard_link;
            break;
        case '2':
            entry.kind = TarEntry::Kind::symbolic_link;
            break;
        case '3':
            entry.kind = TarEntry::Kind::character_device;
            break;
        case '4':
            entry.kind = TarEntry::Kind::block_device;
            break;
        case '5':
            entry.kind = TarEntry::Kind::directory;
            break;
        case '6':
            entry.kind = TarEntry::Kind::fifo;
            break;
        default:
            throw Failure("a tar archive has an entry of a kind this mym does not read");
        }
        entry.name = field(block, 100);
        // A ustar header has a prefix for the name, to go before it.
        if (std::memcmp(block + 257, "ustar", 5) == 0) {
            const std::string prefix = field(block + 345, 155);
            if (!prefix.empty()) {
                entry.name = prefix + "/" + entry.name;
            }
        }
        entry.link = field(block + 157, 100);
        entry.mode = number32(block + 100, 8) & 07777;
        entry.uid = number32(block + 108, 8);
        entry.gid = number32(block + 116, 8);
        entry.mtime = static_cast<std::int64_t>(number(block + 136, 12));
        entry.size = size;

        if (long_name) {
            entry.name = *long_name;
        }
        if (long_link) {
            entry.link = *long_link;
        }
        if (pax.path) {
            entry.name = *pax.path;
        }
        if (pax.link) {
            entry.link = *pax.link;
        }
        if (pax.size) {
            entry.size = *pax.size;
        }
        if (pax.uid && *pax.uid <= 0xffff'ffffu) {
            entry.uid = static_cast<std::uint32_t>(*pax.uid);
        }
        if (pax.gid && *pax.gid <= 0xffff'ffffu) {
            entry.gid = static_cast<std::uint32_t>(*pax.gid);
        }
        if (pax.mtime) {
            entry.mtime = *pax.mtime;
        }
        entry.xattrs = std::move(pax.xattrs);
        if (entry.name.find('\0') != std::string::npos ||
            entry.link.find('\0') != std::string::npos) {
            throw Failure("a name in a tar archive has a NUL in it");
        }
        // Only a file has data. What a header says the size of anything
        // else is means nothing.
        if (entry.kind != TarEntry::Kind::file) {
            entry.size = 0;
        }
        if (entry.size > (std::uint64_t{1} << 62)) {
            throw Failure("a file in a tar archive is larger than any file");
        }
        left_ = entry.size;
        padding_ = (block_size - entry.size % block_size) % block_size;
        consumed_ = 0;
        return true;
    }
}

std::size_t TarReader::read(std::uint8_t* out, std::size_t capacity) {
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(capacity, left_));
    if (want == 0) {
        return 0;
    }
    source_.read_exact(out, want);
    left_ -= want;
    offset_ += want;
    consumed_ += want;
    return want;
}

} // namespace mymcli::container
