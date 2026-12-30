#pragma once

// Streams of bytes: a file of the host or a part of one, memory, and what a
// gzip or a zstd stream holds. A layer of a container image is read through
// these from end to end, twice, and never held whole.

#include "common.hpp"

#include <cstddef>
#include <fstream>
#include <memory>
#include <span>

namespace mymcli::container {

class Source {
public:
    Source() = default;
    virtual ~Source() = default;
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    /// Reads up to `capacity` bytes, and none only at the end. Throws
    /// Failure if the host fails or the stream is malformed.
    virtual std::size_t read(std::uint8_t* out, std::size_t capacity) = 0;

    /// Reads exactly `count` bytes, or throws Failure: the stream is cut
    /// short.
    void read_exact(std::uint8_t* out, std::size_t count);
    /// Passes over `count` bytes, or throws Failure.
    void skip(std::uint64_t count);
    /// Reads to the end and returns how many bytes that was.
    std::uint64_t drain();
};

class MemorySource final : public Source {
public:
    explicit MemorySource(std::span<const std::uint8_t> bytes) noexcept : rest_(bytes) {}
    std::size_t read(std::uint8_t* out, std::size_t capacity) override;

private:
    std::span<const std::uint8_t> rest_;
};

/// `size` bytes of a file of the host from `offset` on. The path is UTF-8.
class FileSource final : public Source {
public:
    FileSource(const std::string& path, std::uint64_t offset, std::uint64_t size);
    std::size_t read(std::uint8_t* out, std::size_t capacity) override;

private:
    std::ifstream file_;
    std::uint64_t left_;
};

/// The size of a file of the host. Throws Failure if there is none.
std::uint64_t file_size(const std::string& path);

/// What `raw` holds once it is decompressed, if it begins as a gzip or a
/// zstd stream does, and `raw` itself otherwise (INT-CTR-002).
std::unique_ptr<Source> decompressed(std::unique_ptr<Source> raw);

} // namespace mymcli::container
