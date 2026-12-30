// The part of host::Memory that is the same on every host: which chunks are
// in use.
#include "core/host/memory.hpp"

namespace mym::host {

Memory::Memory(std::size_t size)
    : data_(host_reserve(size)), size_(size), committed_((size + chunk_size - 1) / chunk_size) {}

Memory::~Memory() {
    host_release(data_, size_);
}

std::size_t Memory::chunk_bytes(std::size_t chunk) const noexcept {
    const std::size_t start = chunk * chunk_size;
    return size_ - start < chunk_size ? size_ - start : chunk_size;
}

void Memory::commit_chunk(std::size_t chunk) {
    host_commit(data_ + chunk * chunk_size, chunk_bytes(chunk));
    committed_[chunk] = true;
}

void Memory::clear() {
    for (std::size_t chunk = 0; chunk < committed_.size(); ++chunk) {
        if (committed_[chunk]) {
            host_discard(data_ + chunk * chunk_size, chunk_bytes(chunk));
            committed_[chunk] = false;
        }
    }
}

} // namespace mym::host
