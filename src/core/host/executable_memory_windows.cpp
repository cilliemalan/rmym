// Executable memory on Windows: address space is reserved up front and
// committed as code is written to it, since Windows charges committed memory
// whether or not it is touched; and a page's protection is changed around a
// write.
#include "core/host/executable_memory.hpp"

#include <cstring>
#include <new>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace mym::host {

ExecutableMemory::ExecutableMemory(std::size_t size) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    page_size_ = info.dwPageSize;
    size_ = (size + page_size_ - 1) / page_size_ * page_size_;
    void* const memory = VirtualAlloc(nullptr, size_, MEM_RESERVE, PAGE_NOACCESS);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    data_ = static_cast<u8*>(memory);
}

ExecutableMemory::~ExecutableMemory() {
    VirtualFree(data_, 0, MEM_RELEASE);
}

void ExecutableMemory::write(std::size_t offset, const u8* bytes, std::size_t length) {
    if (length == 0) {
        return;
    }
    const std::size_t first = offset / page_size_ * page_size_;
    const std::size_t end = (offset + length + page_size_ - 1) / page_size_ * page_size_;
    // Commits what is not yet committed, and makes all of it writable.
    if (VirtualAlloc(data_ + first, end - first, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
        throw std::bad_alloc();
    }
    std::memcpy(data_ + offset, bytes, length);
    DWORD previous = 0;
    if (VirtualProtect(data_ + first, end - first, PAGE_EXECUTE_READ, &previous) == 0) {
        throw std::bad_alloc();
    }
    FlushInstructionCache(GetCurrentProcess(), data_ + offset, length);
}

} // namespace mym::host
