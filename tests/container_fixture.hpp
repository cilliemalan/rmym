#pragma once

// What the tests of container images are made with: tar archives, gzip and
// zstd streams and image layouts, built here in the simplest forms those
// formats have, and a reader of the EROFS file systems that come out.

#include "common/sha256.hpp"
#include "container/common.hpp"
#include "container/erofs.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace mymtest {

using mymcli::container::Bytes;

inline Bytes bytes_of_text(std::string_view text) {
    return {text.begin(), text.end()};
}

inline std::string sha256_hex(const Bytes& data) {
    mym::Sha256 hash;
    hash.add(data.data(), data.size());
    std::string text;
    for (const std::uint8_t byte : hash.finish()) {
        text += "0123456789abcdef"[byte >> 4];
        text += "0123456789abcdef"[byte & 15];
    }
    return text;
}

/// What an entry of a tar archive has besides its name and its bytes.
struct TarExtra {
    std::uint32_t uid = 0;
    std::uint32_t gid = 0;
    std::int64_t mtime = 1'700'000'000;
    std::vector<std::pair<std::string, std::string>> xattrs;
};

/// Writes tar archives: ustar headers, with a pax header before an entry
/// that has what ustar has no room for.
class TarWriter {
public:
    using Extra = TarExtra;

    void file(const std::string& name, const Bytes& data, std::uint32_t mode = 0644,
              const Extra& extra = {}) {
        entry('0', name, "", mode, data, extra);
    }
    void directory(const std::string& name, std::uint32_t mode = 0755, const Extra& extra = {}) {
        entry('5', name, "", mode, {}, extra);
    }
    void symlink(const std::string& name, const std::string& target) {
        entry('2', name, target, 0777, {}, {});
    }
    void hard_link(const std::string& name, const std::string& target) {
        entry('1', name, target, 0644, {}, {});
    }
    void special(char type, const std::string& name) { entry(type, name, "", 0644, {}, {}); }
    void whiteout(const std::string& directory, const std::string& name) {
        file((directory.empty() ? "" : directory + "/") + ".wh." + name, {});
    }
    void opaque(const std::string& directory) { file(directory + "/.wh..wh..opq", {}); }

    /// A header as it is, for the tests that want one wrong.
    void raw(const Bytes& block) { out_.insert(out_.end(), block.begin(), block.end()); }

    /// A header block for an entry, its checksum in place.
    static Bytes header(char type, const std::string& name, const std::string& link,
                        std::uint32_t mode, std::uint64_t size, const Extra& extra = {}) {
        Bytes block(512);
        const auto text = [&](std::size_t at, std::size_t width, const std::string& value) {
            std::memcpy(block.data() + at, value.data(), std::min(width, value.size()));
        };
        const auto octal = [&](std::size_t at, std::size_t width, std::uint64_t value) {
            for (std::size_t index = width - 1; index-- > 0;) {
                block[at + index] = static_cast<std::uint8_t>('0' + (value & 7));
                value >>= 3;
            }
        };
        text(0, 100, name);
        octal(100, 8, mode);
        octal(108, 8, extra.uid);
        octal(116, 8, extra.gid);
        octal(124, 12, size);
        octal(136, 12, static_cast<std::uint64_t>(extra.mtime));
        block[156] = static_cast<std::uint8_t>(type);
        text(157, 100, link);
        text(257, 6, "ustar");
        text(263, 2, "00");
        finish(block);
        return block;
    }

    /// Sets the checksum of a header block.
    static void finish(Bytes& block) {
        std::memset(block.data() + 148, ' ', 8);
        std::uint32_t sum = 0;
        for (const std::uint8_t byte : block) {
            sum += byte;
        }
        for (std::size_t index = 6; index-- > 0;) {
            block[148 + index] = static_cast<std::uint8_t>('0' + (sum & 7));
            sum >>= 3;
        }
        block[154] = 0;
    }

    /// The archive, with the two blocks of zeroes that end one.
    Bytes finish() const {
        Bytes all = out_;
        all.resize(all.size() + 1024);
        return all;
    }

    void data(const Bytes& bytes) {
        out_.insert(out_.end(), bytes.begin(), bytes.end());
        out_.resize((out_.size() + 511) / 512 * 512);
    }

private:
    void entry(char type, const std::string& name, const std::string& link, std::uint32_t mode,
               const Bytes& bytes, const Extra& extra) {
        std::string pax;
        const auto record = [&](const std::string& key, const std::string& value) {
            // The length counts itself.
            const std::size_t rest = key.size() + value.size() + 3;
            std::size_t length = rest + 1;
            while (std::to_string(length).size() + rest != length) {
                length = std::to_string(length).size() + rest;
            }
            pax += std::to_string(length) + " " + key + "=" + value + "\n";
        };
        if (name.size() > 100) {
            record("path", name);
        }
        if (link.size() > 100) {
            record("linkpath", link);
        }
        for (const auto& [key, value] : extra.xattrs) {
            record("SCHILY.xattr." + key, value);
        }
        if (!pax.empty()) {
            raw(header('x', "pax", "", 0644, pax.size()));
            data(bytes_of_text(pax));
        }
        raw(header(type, name.substr(0, 100), link.substr(0, 100), mode, bytes.size(), extra));
        data(bytes);
    }

    Bytes out_;
};

/// A CRC-32 as gzip has it.
inline std::uint32_t crc32_of(const Bytes& data) {
    std::uint32_t crc = 0xffff'ffff;
    for (const std::uint8_t byte : data) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xedb8'8320u & (0u - (crc & 1)));
        }
    }
    return ~crc;
}

/// A gzip member that holds the data as it is, in stored blocks: gzip with
/// no compressor.
inline Bytes gzip_stored(const Bytes& data) {
    Bytes out = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff};
    std::size_t at = 0;
    do {
        const std::size_t count = std::min<std::size_t>(data.size() - at, 0xffff);
        out.push_back(at + count == data.size() ? 1 : 0); // the last block says so
        out.push_back(static_cast<std::uint8_t>(count));
        out.push_back(static_cast<std::uint8_t>(count >> 8));
        out.push_back(static_cast<std::uint8_t>(~count));
        out.push_back(static_cast<std::uint8_t>(~count >> 8));
        out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(at),
                   data.begin() + static_cast<std::ptrdiff_t>(at + count));
        at += count;
    } while (at < data.size());
    const std::uint32_t crc = crc32_of(data);
    for (const std::uint32_t word : {crc, static_cast<std::uint32_t>(data.size())}) {
        for (int shift = 0; shift < 32; shift += 8) {
            out.push_back(static_cast<std::uint8_t>(word >> shift));
        }
    }
    return out;
}

/// A zstd frame that holds the data as it is, in raw blocks.
inline Bytes zstd_raw(const Bytes& data) {
    // The magic number, and a header that says: one segment, and the size
    // of the content in four bytes.
    Bytes out = {0x28, 0xb5, 0x2f, 0xfd, 0x80 | 0x20};
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>(data.size() >> shift));
    }
    std::size_t at = 0;
    do {
        const std::size_t count = std::min<std::size_t>(data.size() - at, 100'000);
        const std::uint32_t head =
            static_cast<std::uint32_t>(count << 3) | (at + count == data.size() ? 1u : 0u);
        out.push_back(static_cast<std::uint8_t>(head));
        out.push_back(static_cast<std::uint8_t>(head >> 8));
        out.push_back(static_cast<std::uint8_t>(head >> 16));
        out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(at),
                   data.begin() + static_cast<std::ptrdiff_t>(at + count));
        at += count;
    } while (at < data.size());
    return out;
}

/// A directory of the host for a test, removed again with what is in it.
class TempDirectory {
public:
    TempDirectory() {
        std::random_device random;
        path_ = std::filesystem::temp_directory_path() /
                ("mymtest-" + std::to_string(random()) + "-" + std::to_string(random()));
        std::filesystem::create_directories(path_);
    }
    ~TempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    /// The path of something in it, as UTF-8.
    std::string path(const std::string& name = "") const {
        const std::u8string utf8 = (name.empty() ? path_ : path_ / name).u8string();
        return {utf8.begin(), utf8.end()};
    }

    void write(const std::string& name, const Bytes& data) const {
        const std::filesystem::path target = path_ / name;
        std::filesystem::create_directories(target.parent_path());
        std::ofstream out(target, std::ios::binary);
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }

    Bytes read(const std::string& name) const {
        std::ifstream in(path_ / name, std::ios::binary);
        const std::vector<char> bytes{std::istreambuf_iterator<char>(in),
                                      std::istreambuf_iterator<char>()};
        return {bytes.begin(), bytes.end()};
    }

    bool has(const std::string& name) const { return std::filesystem::exists(path_ / name); }

private:
    std::filesystem::path path_;
};

/// The files of an image layout, by name, as they are put together.
struct LayoutFiles {
    std::map<std::string, Bytes> files;
    std::vector<std::string> manifests; // the descriptors of the index, as JSON

    /// Adds a blob and returns its digest, as an image names it.
    std::string blob(const Bytes& data) {
        const std::string hex = sha256_hex(data);
        files["blobs/sha256/" + hex] = data;
        return "sha256:" + hex;
    }

    /// Adds an image of the given layers, each a blob as it is to be
    /// stored, and returns its manifest's digest. `listed` is the platform
    /// its descriptor in the index states, or nothing for none.
    std::string image(const std::vector<Bytes>& layers, const std::string& architecture = "riscv64",
                      const std::string& config_more = "", bool listed = true) {
        const std::string config = "{\"architecture\":\"" + architecture +
                                   "\",\"os\":\"linux\",\"config\":{" + config_more + "}}";
        std::string manifest = "{\"schemaVersion\":2,\"config\":{\"digest\":\"" +
                               blob(bytes_of_text(config)) + "\"},\"layers\":[";
        for (std::size_t index = 0; index < layers.size(); ++index) {
            manifest += (index != 0 ? "," : "") + std::string("{\"digest\":\"") +
                        blob(layers[index]) + "\"}";
        }
        manifest += "]}";
        const std::string digest = blob(bytes_of_text(manifest));
        manifests.push_back(
            "{\"digest\":\"" + digest + "\"" +
            (listed ? ",\"platform\":{\"architecture\":\"" + architecture + "\",\"os\":\"linux\"}"
                    : "") +
            "}");
        return digest;
    }

    std::string index() const {
        std::string text = "{\"schemaVersion\":2,\"manifests\":[";
        for (std::size_t at = 0; at < manifests.size(); ++at) {
            text += (at != 0 ? "," : "") + manifests[at];
        }
        return text + "]}";
    }

    /// Writes the layout as a directory.
    void write(const TempDirectory& directory, const std::string& name) {
        files["index.json"] = bytes_of_text(index());
        for (const auto& [file, data] : files) {
            directory.write(name + "/" + file, data);
        }
    }

    /// Writes the layout as a tar archive.
    void write_archive(const TempDirectory& directory, const std::string& name) {
        files["index.json"] = bytes_of_text(index());
        TarWriter tar;
        for (const auto& [file, data] : files) {
            tar.file(file.size() > 100 ? "./" + file : file, data);
        }
        directory.write(name, tar.finish());
    }
};

/// Reads an EROFS file system of the kind mym writes, for the tests to see
/// what is in one: every inode extended, every file's data in whole blocks.
class ErofsReader {
public:
    struct File {
        std::uint16_t mode = 0;
        std::uint32_t uid = 0;
        std::uint32_t gid = 0;
        std::uint64_t mtime = 0;
        std::uint32_t links = 0;
        std::uint64_t nid = 0;
        Bytes data;
        std::map<std::string, Bytes> xattrs;
    };

    explicit ErofsReader(Bytes image) : image_(std::move(image)) {
        using namespace mymcli::container::erofs;
        ok_ = image_.size() >= block_size && image_.size() % block_size == 0 &&
              get<std::uint32_t>(super_offset) == magic && image_[super_offset + 12] == 12 &&
              std::uint64_t{get<std::uint32_t>(super_offset + 36)} * block_size == image_.size();
        if (ok_) {
            walk("", get<std::uint16_t>(super_offset + 14));
        }
    }

    bool ok() const noexcept { return ok_; }
    std::uint64_t inodes() const {
        return get<std::uint64_t>(mymcli::container::erofs::super_offset + 16);
    }
    /// Every file, by its path from the root, which is "".
    const std::map<std::string, File>& files() const noexcept { return files_; }
    const File& at(const std::string& path) const { return files_.at(path); }
    bool has(const std::string& path) const { return files_.contains(path); }
    std::string text(const std::string& path) const {
        const Bytes& data = at(path).data;
        return {data.begin(), data.end()};
    }

private:
    template <typename T>
    T get(std::uint64_t at) const {
        T value{};
        if (at + sizeof(T) <= image_.size()) {
            std::memcpy(&value, image_.data() + at, sizeof(T));
        } else {
            ok_ = false;
        }
        return value;
    }

    File read_inode(std::uint64_t nid) {
        using namespace mymcli::container::erofs;
        const std::uint64_t at = nid * slot_size;
        File file;
        file.nid = nid;
        ok_ = ok_ && get<std::uint16_t>(at) == 1; // extended, plain
        const std::uint16_t xattr_count = get<std::uint16_t>(at + 2);
        file.mode = get<std::uint16_t>(at + 4);
        const std::uint64_t size = get<std::uint64_t>(at + 8);
        const std::uint32_t block = get<std::uint32_t>(at + 16);
        file.uid = get<std::uint32_t>(at + 24);
        file.gid = get<std::uint32_t>(at + 28);
        file.mtime = get<std::uint64_t>(at + 32);
        file.links = get<std::uint32_t>(at + 44);
        if (size != 0) {
            const std::uint64_t start = std::uint64_t{block} * block_size;
            if (start + size > image_.size()) {
                ok_ = false;
                return file;
            }
            file.data.assign(image_.begin() + static_cast<std::ptrdiff_t>(start),
                             image_.begin() + static_cast<std::ptrdiff_t>(start + size));
        }
        if (xattr_count != 0) {
            static const std::map<std::uint8_t, std::string> prefixes = {
                {1, "user."},
                {2, "system.posix_acl_access"},
                {3, "system.posix_acl_default"},
                {4, "trusted."},
                {6, "security."}};
            const std::uint64_t end = at + inode_size + 12 + 4 * std::uint64_t{xattr_count - 1u};
            std::uint64_t entry = at + inode_size + 12;
            while (entry < end && ok_) {
                const std::uint8_t name_size = get<std::uint8_t>(entry);
                const std::uint8_t index = get<std::uint8_t>(entry + 1);
                const std::uint16_t value_size = get<std::uint16_t>(entry + 2);
                if (entry + 4 + name_size + value_size > end || !prefixes.contains(index)) {
                    ok_ = false;
                    break;
                }
                const auto* const name = image_.data() + entry + 4;
                file.xattrs[prefixes.at(index) + std::string(name, name + name_size)] =
                    Bytes(name + name_size, name + name_size + value_size);
                entry += (4u + name_size + value_size + 3u) / 4 * 4;
            }
        }
        return file;
    }

    void walk(const std::string& path, std::uint64_t nid) {
        using namespace mymcli::container::erofs;
        File file = read_inode(nid);
        const bool directory = (file.mode & 0170000) == 0040000;
        const Bytes data = file.data;
        files_[path] = std::move(file);
        if (!directory || !ok_) {
            return;
        }
        std::string before;
        for (std::size_t start = 0; start < data.size(); start += block_size) {
            const std::size_t length = std::min<std::size_t>(block_size, data.size() - start);
            const auto word = [&](std::size_t at) {
                return static_cast<std::uint16_t>(data[start + at] | data[start + at + 1] << 8);
            };
            const std::size_t count = word(8) / dirent_size;
            for (std::size_t index = 0; index < count; ++index) {
                const std::size_t entry = index * dirent_size;
                std::uint64_t child = 0;
                std::memcpy(&child, data.data() + start + entry, 8);
                const std::size_t from = word(entry + 8);
                std::size_t to = index + 1 < count ? word(entry + dirent_size + 8) : length;
                if (from > to || to > length) {
                    ok_ = false;
                    return;
                }
                while (to > from && data[start + to - 1] == 0) {
                    --to; // the last name of a block ends at a NUL or at the block's end
                }
                const std::string name(data.begin() + static_cast<std::ptrdiff_t>(start + from),
                                       data.begin() + static_cast<std::ptrdiff_t>(start + to));
                ok_ = ok_ && (before.empty() || before < name); // in order, as they are searched
                before = name;
                if (name == ".") {
                    ok_ = ok_ && child == nid;
                } else if (name != "..") {
                    walk(path.empty() ? name : path + "/" + name, child);
                }
            }
        }
    }

    Bytes image_;
    mutable bool ok_ = false;
    std::map<std::string, File> files_;
};

} // namespace mymtest
