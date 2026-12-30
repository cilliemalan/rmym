#include "core/host/file.hpp"

#include <algorithm>
#include <limits>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "core/error.hpp"

namespace mym::host {

File::File(const std::string& path, bool writable) {
    // The path is UTF-8 on every host (INT-CFG-005); Windows wants UTF-16.
    std::wstring wide;
    if (!path.empty()) {
        if (path.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            throw Error(ErrorCode::host_failure, "a disk file cannot be opened");
        }
        const int size = static_cast<int>(path.size());
        const int count =
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), size, nullptr, 0);
        if (count <= 0) {
            throw Error(ErrorCode::host_failure, "a disk file's path is not UTF-8");
        }
        wide.resize(static_cast<std::size_t>(count));
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), size, wide.data(), count);
    }
    const DWORD access = writable ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    const HANDLE handle =
        CreateFileW(wide.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        throw Error(ErrorCode::host_failure, "a disk file cannot be opened");
    }
    LARGE_INTEGER size{};
    if (GetFileType(handle) != FILE_TYPE_DISK || GetFileSizeEx(handle, &size) == 0 ||
        size.QuadPart < 0) {
        CloseHandle(handle);
        throw Error(ErrorCode::host_failure, "a disk file is not a file that can be read");
    }
    handle_ = handle;
    size_ = static_cast<u64>(size.QuadPart);
}

File::~File() {
    CloseHandle(static_cast<HANDLE>(handle_));
}

bool File::read_at(u64 offset, u8* buffer, std::size_t length) const noexcept {
    while (length != 0) {
        // The offset travels with the read, so the handle's own position,
        // which this also moves, is never relied on.
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset);
        at.OffsetHigh = static_cast<DWORD>(offset >> 32);
        const DWORD wanted = static_cast<DWORD>(std::min<std::size_t>(length, DWORD{1} << 30));
        DWORD count = 0;
        if (ReadFile(static_cast<HANDLE>(handle_), buffer, wanted, &count, &at) == 0 ||
            count == 0) {
            return false; // an error, or the end of a file that has become shorter
        }
        buffer += count;
        offset += count;
        length -= count;
    }
    return true;
}

bool File::write_at(u64 offset, const u8* buffer, std::size_t length) noexcept {
    if (offset > size_ || length > size_ - offset) {
        return false;
    }
    while (length != 0) {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset);
        at.OffsetHigh = static_cast<DWORD>(offset >> 32);
        const DWORD wanted = static_cast<DWORD>(std::min<std::size_t>(length, DWORD{1} << 30));
        DWORD count = 0;
        if (WriteFile(static_cast<HANDLE>(handle_), buffer, wanted, &count, &at) == 0 ||
            count == 0) {
            return false;
        }
        buffer += count;
        offset += count;
        length -= count;
    }
    return true;
}

bool File::sync() noexcept {
    return FlushFileBuffers(static_cast<HANDLE>(handle_)) != 0;
}

} // namespace mym::host
