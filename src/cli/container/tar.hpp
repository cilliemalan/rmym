#pragma once

// A reader of tar archives: the ustar format, with the pax and GNU
// extensions that carry long names, large sizes and extended attributes. A
// layer of a container image is one, and so may an image layout be. It is
// mym's own, and what it reads is untrusted (IMP-CTR-001, IMP-CTR-002).

#include "common.hpp"
#include "source.hpp"

#include <utility>

namespace mymcli::container {

struct TarEntry {
    enum class Kind {
        file,
        hard_link,
        symbolic_link,
        character_device,
        block_device,
        directory,
        fifo
    };

    Kind kind = Kind::file;
    /// As the archive gives it: not yet a path anyone should follow.
    std::string name;
    /// What a link points to.
    std::string link;
    std::uint32_t mode = 0;
    std::uint32_t uid = 0;
    std::uint32_t gid = 0;
    std::int64_t mtime = 0;
    /// How many bytes of data follow: none but for a file.
    std::uint64_t size = 0;
    /// Extended attributes, by their full names.
    std::vector<std::pair<std::string, Bytes>> xattrs;
};

class TarReader {
public:
    explicit TarReader(Source& source) noexcept : source_(source) {}

    /// Reads the next entry's header, passing over what was left unread of
    /// the entry before. False at the end of the archive. Throws Failure
    /// for an archive that is malformed or uses what this reader does not
    /// have.
    bool next(TarEntry& entry);

    /// Reads up to `capacity` bytes of the entry's data; none at its end.
    std::size_t read(std::uint8_t* out, std::size_t capacity);

    /// How far into the archive the entry's data begins.
    std::uint64_t data_offset() const noexcept { return offset_ - consumed_; }

private:
    bool header(std::uint8_t* block);
    Bytes extension(std::uint64_t size);
    void finish_entry();

    Source& source_;
    /// How much of the current entry's data, and of its padding, is unread.
    std::uint64_t left_ = 0;
    std::uint64_t padding_ = 0;
    std::uint64_t offset_ = 0;
    std::uint64_t consumed_ = 0;
};

} // namespace mymcli::container
