// Host memory for Windows: address space is reserved up front and committed a
// chunk at a time, because Windows charges committed memory against the
// system commit limit whether or not it is touched.
#include "core/host/memory.hpp"

#include <new>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace mym::host {

namespace {

constexpr std::size_t chunk_size = std::size_t{1} << 20;

} // namespace

Memory::Memory(std::size_t size) : size_(size) {
    committed_.resize((size + chunk_size - 1) / chunk_size, false);
    void* const mapping = ::VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
    if (mapping == nullptr) {
        throw std::bad_alloc();
    }
    data_ = static_cast<u8*>(mapping);
}

Memory::~Memory() {
    ::VirtualFree(data_, 0, MEM_RELEASE);
}

void Memory::commit(std::size_t offset, std::size_t length) {
    if (length == 0) {
        return;
    }
    const std::size_t first = offset / chunk_size;
    const std::size_t last = (offset + length - 1) / chunk_size;
    for (std::size_t chunk = first; chunk <= last; ++chunk) {
        if (committed_[chunk]) {
            continue;
        }
        const std::size_t start = chunk * chunk_size;
        const std::size_t bytes = (size_ - start < chunk_size) ? size_ - start : chunk_size;
        if (::VirtualAlloc(data_ + start, bytes, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
            throw std::bad_alloc();
        }
        committed_[chunk] = true;
    }
}

void Memory::clear() {
    for (std::size_t chunk = 0; chunk < committed_.size(); ++chunk) {
        if (!committed_[chunk]) {
            continue;
        }
        const std::size_t start = chunk * chunk_size;
        const std::size_t bytes = (size_ - start < chunk_size) ? size_ - start : chunk_size;
        // Decommitted pages read back as zero when committed again.
        ::VirtualFree(data_ + start, bytes, MEM_DECOMMIT);
        committed_[chunk] = false;
    }
}

} // namespace mym::host
