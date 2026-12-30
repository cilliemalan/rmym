// Host memory for Windows: address space is reserved up front and committed a
// chunk at a time, because Windows charges committed memory against the
// system commit limit whether or not it is touched.
#include "core/host/memory.hpp"

#include <new>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace mym::host {

u8* Memory::host_reserve(std::size_t size) {
    void* const mapping = ::VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
    if (mapping == nullptr) {
        throw std::bad_alloc();
    }
    return static_cast<u8*>(mapping);
}

void Memory::host_release(u8* data, std::size_t /*size*/) noexcept {
    ::VirtualFree(data, 0, MEM_RELEASE);
}

void Memory::host_commit(u8* data, std::size_t size) {
    if (::VirtualAlloc(data, size, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
        throw std::bad_alloc();
    }
}

void Memory::host_discard(u8* data, std::size_t size) {
    // Decommitted pages read back as zero when committed again.
    ::VirtualFree(data, size, MEM_DECOMMIT);
}

} // namespace mym::host
