#include "core/host/file.hpp"

#include <cerrno>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/error.hpp"

namespace mym::host {

File::File(const std::string& path, bool writable) {
    do {
        // NOLINTNEXTLINE(*-vararg)
        descriptor_ = ::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    } while (descriptor_ < 0 && errno == EINTR);
    if (descriptor_ < 0) {
        throw Error(ErrorCode::host_failure, "a disk file cannot be opened");
    }
    struct stat status{};
    if (::fstat(descriptor_, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
        ::close(descriptor_);
        throw Error(ErrorCode::host_failure, "a disk file is not a file that can be read");
    }
    size_ = static_cast<u64>(status.st_size);
}

File::~File() {
    ::close(descriptor_);
}

bool File::read_at(u64 offset, u8* buffer, std::size_t length) const noexcept {
    while (length != 0) {
        const ssize_t count = ::pread(descriptor_, buffer, length, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false; // an error, or the end of a file that has become shorter
        }
        buffer += count;
        offset += static_cast<u64>(count);
        length -= static_cast<std::size_t>(count);
    }
    return true;
}

bool File::write_at(u64 offset, const u8* buffer, std::size_t length) noexcept {
    if (offset > size_ || length > size_ - offset) {
        return false;
    }
    while (length != 0) {
        const ssize_t count = ::pwrite(descriptor_, buffer, length, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        buffer += count;
        offset += static_cast<u64>(count);
        length -= static_cast<std::size_t>(count);
    }
    return true;
}

bool File::sync() noexcept {
    int result = 0;
    do {
        result = ::fsync(descriptor_);
    } while (result != 0 && errno == EINTR);
    return result == 0;
}

} // namespace mym::host
