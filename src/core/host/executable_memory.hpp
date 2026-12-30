#pragma once

#include <cstddef>

#include "core/bits.hpp"

namespace mym::host {

/// A block of host memory that machine code is written to and run from: the
/// JIT's code cache (IMP-JIT-024). No page of it is ever writable and
/// executable at the same time (IMP-JIT-025): it is executable, and write()
/// takes that away from the pages it writes for as long as it writes them.
/// Where the host allows it, the block is mapped twice, once to run from and
/// once to write through, and then write() disturbs no thread that is
/// running code from the block. One implementation per host, in
/// executable_memory_<host>.cpp.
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

    /// What write() must not split: a host page.
    std::size_t page_size() const noexcept { return page_size_; }

    /// Whether write() may be called while other threads run code from the
    /// host pages it writes. Where it may not, those threads would find the
    /// pages not executable for as long as the write takes.
    bool writes_beside_running_code() const noexcept { return writes_beside_running_code_; }

    /// Copies `length` bytes to `offset` and leaves them executable. The
    /// range must lie inside the block. Unless writes_beside_running_code(),
    /// no thread may be running code from the host pages the range touches.
    /// Throws std::bad_alloc if the host refuses.
    void write(std::size_t offset, const u8* bytes, std::size_t length);

private:
    u8* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t page_size_ = 0;
    /// The second mapping of the block, which is writable, where there is one.
    u8* writable_ = nullptr;
    bool writes_beside_running_code_ = false;
};

} // namespace mym::host
