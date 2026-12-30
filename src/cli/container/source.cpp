#include "source.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>

#include <zlib.h>
#include <zstd.h>

namespace mymcli::container {

void Source::read_exact(std::uint8_t* out, std::size_t count) {
    while (count != 0) {
        const std::size_t got = read(out, count);
        if (got == 0) {
            throw Failure("the data is cut short");
        }
        out += got;
        count -= got;
    }
}

void Source::skip(std::uint64_t count) {
    std::array<std::uint8_t, 65536> scratch{};
    while (count != 0) {
        const std::size_t want =
            static_cast<std::size_t>(std::min<std::uint64_t>(count, scratch.size()));
        read_exact(scratch.data(), want);
        count -= want;
    }
}

std::uint64_t Source::drain() {
    std::array<std::uint8_t, 65536> scratch{};
    std::uint64_t total = 0;
    while (const std::size_t got = read(scratch.data(), scratch.size())) {
        total += got;
    }
    return total;
}

std::size_t MemorySource::read(std::uint8_t* out, std::size_t capacity) {
    const std::size_t count = std::min(capacity, rest_.size());
    if (count != 0) {
        std::memcpy(out, rest_.data(), count);
    }
    rest_ = rest_.subspan(count);
    return count;
}

namespace {

std::filesystem::path host_path(const std::string& path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

} // namespace

FileSource::FileSource(const std::string& path, std::uint64_t offset, std::uint64_t size)
    : file_(host_path(path), std::ios::binary), left_(size) {
    if (!file_ || !file_.seekg(static_cast<std::streamoff>(offset))) {
        throw Failure("cannot read " + path);
    }
}

std::size_t FileSource::read(std::uint8_t* out, std::size_t capacity) {
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(capacity, left_));
    if (want == 0) {
        return 0;
    }
    file_.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(want));
    const std::size_t got = static_cast<std::size_t>(file_.gcount());
    if (got == 0) {
        throw Failure("a file is shorter than it was, or cannot be read");
    }
    left_ -= got;
    return got;
}

std::uint64_t file_size(const std::string& path) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(host_path(path), error);
    if (error) {
        throw Failure("cannot read " + path);
    }
    return size;
}

namespace {

constexpr std::size_t buffer_size = 65536;

/// A source with its first bytes read ahead, to tell what it is.
class PeekedSource final : public Source {
public:
    explicit PeekedSource(std::unique_ptr<Source> inner) : inner_(std::move(inner)) {
        while (count_ < head_.size()) {
            const std::size_t got = inner_->read(head_.data() + count_, head_.size() - count_);
            if (got == 0) {
                break;
            }
            count_ += got;
        }
    }

    bool begins_with(std::initializer_list<std::uint8_t> magic) const noexcept {
        return count_ >= magic.size() && std::equal(magic.begin(), magic.end(), head_.begin());
    }

    std::size_t read(std::uint8_t* out, std::size_t capacity) override {
        if (taken_ < count_) {
            const std::size_t count = std::min(capacity, count_ - taken_);
            std::memcpy(out, head_.data() + taken_, count);
            taken_ += count;
            return count;
        }
        return inner_->read(out, capacity);
    }

private:
    std::unique_ptr<Source> inner_;
    std::array<std::uint8_t, 4> head_{};
    std::size_t count_ = 0;
    std::size_t taken_ = 0;
};

/// What a gzip stream holds: one member after another, as gzip allows.
class GzipSource final : public Source {
public:
    explicit GzipSource(std::unique_ptr<Source> inner) : inner_(std::move(inner)) {
        // 15 bits of window, and 16 more to say that the wrapper is gzip's.
        if (inflateInit2(&stream_, 15 + 16) != Z_OK) {
            throw Failure("cannot start reading a gzip stream");
        }
    }
    ~GzipSource() override { inflateEnd(&stream_); }

    std::size_t read(std::uint8_t* out, std::size_t capacity) override {
        stream_.next_out = out;
        stream_.avail_out = static_cast<uInt>(std::min<std::size_t>(capacity, 1u << 30));
        const uInt wanted = stream_.avail_out;
        while (stream_.avail_out == wanted && !ended_) {
            if (stream_.avail_in == 0) {
                stream_.next_in = input_.data();
                stream_.avail_in = static_cast<uInt>(inner_->read(input_.data(), input_.size()));
                if (stream_.avail_in == 0) {
                    if (!between_members_) {
                        throw Failure("a gzip stream is cut short");
                    }
                    ended_ = true;
                    break;
                }
            }
            if (between_members_) {
                // Zeroes after a member are padding; anything else begins
                // the next.
                if (*stream_.next_in == 0) {
                    ++stream_.next_in;
                    --stream_.avail_in;
                    continue;
                }
                if (inflateReset(&stream_) != Z_OK) {
                    throw Failure("cannot go on reading a gzip stream");
                }
                between_members_ = false;
            }
            const int result = inflate(&stream_, Z_NO_FLUSH);
            if (result == Z_STREAM_END) {
                between_members_ = true;
            } else if (result != Z_OK && result != Z_BUF_ERROR) {
                throw Failure("a gzip stream is malformed");
            }
        }
        return wanted - stream_.avail_out;
    }

private:
    std::unique_ptr<Source> inner_;
    z_stream stream_{};
    std::array<std::uint8_t, buffer_size> input_{};
    bool between_members_ = false;
    bool ended_ = false;
};

/// What a zstd stream holds: one frame after another.
class ZstdSource final : public Source {
public:
    explicit ZstdSource(std::unique_ptr<Source> inner)
        : inner_(std::move(inner)), stream_(ZSTD_createDStream()) {
        if (stream_ == nullptr) {
            throw Failure("cannot start reading a zstd stream");
        }
        // A frame may ask for a window as large as it likes; this is the
        // largest the format's own tools make without being told to.
        ZSTD_DCtx_setParameter(stream_, ZSTD_d_windowLogMax, 27);
    }
    ~ZstdSource() override { ZSTD_freeDStream(stream_); }

    std::size_t read(std::uint8_t* out, std::size_t capacity) override {
        ZSTD_outBuffer output{out, capacity, 0};
        while (output.pos == 0) {
            if (input_.pos == input_.size) {
                const std::size_t got = inner_->read(buffer_.data(), buffer_.size());
                if (got == 0) {
                    if (in_frame_) {
                        throw Failure("a zstd stream is cut short");
                    }
                    break;
                }
                input_ = ZSTD_inBuffer{buffer_.data(), got, 0};
            }
            const std::size_t result = ZSTD_decompressStream(stream_, &output, &input_);
            if (ZSTD_isError(result) != 0) {
                throw Failure("a zstd stream is malformed");
            }
            in_frame_ = result != 0;
        }
        return output.pos;
    }

private:
    std::unique_ptr<Source> inner_;
    ZSTD_DStream* stream_;
    std::array<std::uint8_t, buffer_size> buffer_{};
    ZSTD_inBuffer input_{buffer_.data(), 0, 0};
    bool in_frame_ = false;
};

} // namespace

std::unique_ptr<Source> decompressed(std::unique_ptr<Source> raw) {
    auto peeked = std::make_unique<PeekedSource>(std::move(raw));
    if (peeked->begins_with({0x1f, 0x8b})) {
        return std::make_unique<GzipSource>(std::move(peeked));
    }
    if (peeked->begins_with({0x28, 0xb5, 0x2f, 0xfd})) {
        return std::make_unique<ZstdSource>(std::move(peeked));
    }
    return peeked;
}

} // namespace mymcli::container
