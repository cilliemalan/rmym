// Host memory for POSIX systems: anonymous mappings are committed by the
// kernel on first touch, so committing is nothing to do.
#include "core/host/memory.hpp"

#include <new>

#include <sys/mman.h>

namespace mym::host {

namespace {

int mapping_flags() noexcept {
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(MAP_NORESERVE)
    flags |= MAP_NORESERVE;
#endif
    return flags;
}

} // namespace

u8* Memory::host_reserve(std::size_t size) {
    void* const mapping = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, mapping_flags(), -1, 0);
    if (mapping == MAP_FAILED) {
        throw std::bad_alloc();
    }
    return static_cast<u8*>(mapping);
}

void Memory::host_release(u8* data, std::size_t size) noexcept {
    ::munmap(data, size);
}

void Memory::host_commit(u8* /*data*/, std::size_t /*size*/) {}

void Memory::host_discard(u8* data, std::size_t size) {
    // Mapping fresh pages over the old ones drops them and reads back as zero.
    if (::mmap(data, size, PROT_READ | PROT_WRITE, mapping_flags() | MAP_FIXED, -1, 0) ==
        MAP_FAILED) {
        throw std::bad_alloc();
    }
}

} // namespace mym::host
