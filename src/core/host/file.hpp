#pragma once

#include <cstddef>
#include <string>

#include "core/bits.hpp"

namespace mym::host {

/// A file of the host, opened for reading: what a disk reads its disk file
/// through (IMP-DISK-001). A read names its offset, so a file has no
/// position that two harts could share. Opening and reading are in
/// file_<host>.cpp, one implementation per host.
class File {
public:
    /// Opens the file at a path, which is UTF-8 on every host. Throws
    /// Error(host_failure) if the host refuses, or if it is not a regular
    /// file.
    explicit File(const std::string& path);
    ~File();

    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&&) = delete;
    File& operator=(File&&) = delete;

    /// How long the file was when it was opened.
    u64 size() const noexcept { return size_; }

    /// Reads `length` bytes at `offset` into `buffer`. False if the host
    /// fails, or has fewer bytes there than that.
    bool read_at(u64 offset, u8* buffer, std::size_t length) const noexcept;

private:
#if defined(_WIN32)
    void* handle_ = nullptr;
#else
    int descriptor_ = -1;
#endif
    u64 size_ = 0;
};

} // namespace mym::host
