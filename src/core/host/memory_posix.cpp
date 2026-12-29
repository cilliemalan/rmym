// Host memory for POSIX systems: anonymous mappings are committed by the
// kernel on first touch, so there is nothing to track.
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

Memory::Memory(std::size_t size) : size_(size) {
    void* const mapping = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, mapping_flags(), -1, 0);
    if (mapping == MAP_FAILED) {
        throw std::bad_alloc();
    }
    data_ = static_cast<u8*>(mapping);
}

Memory::~Memory() {
    ::munmap(data_, size_);
}

void Memory::commit(std::size_t /*offset*/, std::size_t /*length*/) {}

void Memory::clear() {
    // Mapping fresh pages over the old ones drops them and reads back as zero.
    if (::mmap(data_, size_, PROT_READ | PROT_WRITE, mapping_flags() | MAP_FIXED, -1, 0) ==
        MAP_FAILED) {
        throw std::bad_alloc();
    }
}

} // namespace mym::host
