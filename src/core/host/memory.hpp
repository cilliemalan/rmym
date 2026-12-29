#pragma once

#include <cstddef>
#include <vector>

#include "core/bits.hpp"

namespace mym::host {

/// A large, zero-filled block of host memory that costs nothing until it is
/// touched (IMP-MEM-004). One implementation per host, in memory_<host>.cpp.
class Memory {
public:
    /// Reserves `size` bytes. Throws std::bad_alloc if the host refuses.
    explicit Memory(std::size_t size);
    ~Memory();

    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;
    Memory(Memory&&) = delete;
    Memory& operator=(Memory&&) = delete;

    u8* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }

    /// Makes [offset, offset + length) usable. Must be called before the range
    /// is first read or written; the range must lie inside the block. Throws
    /// std::bad_alloc if the host has no memory left.
    void commit(std::size_t offset, std::size_t length);

    /// Returns the whole block to zeroes and gives its memory back to the host.
    void clear();

private:
    u8* data_ = nullptr;
    std::size_t size_ = 0;
    /// Which chunks are committed, on hosts that need to be told.
    std::vector<bool> committed_;
};

} // namespace mym::host
