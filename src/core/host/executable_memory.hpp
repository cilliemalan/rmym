#pragma once

#include <cstddef>

#include "core/bits.hpp"

namespace mym::host {

/// A block of host memory that machine code is written to and run from: the
/// JIT's code cache (IMP-JIT-024). No page of it is ever writable and
/// executable at the same time (IMP-JIT-025): it is executable, and write()
/// takes that away from the pages it writes for as long as it writes them.
/// One implementation per host, in executable_memory_<host>.cpp.
class ExecutableMemory {
public:
    /// Reserves `size` bytes, rounded up to whole host pages. Throws
    /// std::bad_alloc if the host refuses.
    explicit ExecutableMemory(std::size_t size);
    ~ExecutableMemory();

    ExecutableMemory(const ExecutableMemory&) = delete;
    ExecutableMemory& operator=(const ExecutableMemory&) = delete;
    ExecutableMemory(ExecutableMemory&&) = delete;
    ExecutableMemory& operator=(ExecutableMemory&&) = delete;

    u8* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }

    /// Copies `length` bytes to `offset` and leaves them executable. The
    /// range must lie inside the block. No thread may be running code from
    /// the host pages the range touches. Throws std::bad_alloc if the host
    /// refuses.
    void write(std::size_t offset, const u8* bytes, std::size_t length);

private:
    u8* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t page_size_ = 0;
};

} // namespace mym::host
