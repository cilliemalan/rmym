#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>

#include "core/bits.hpp"

namespace mym::host {

/// A large, zero-filled block of host memory that costs nothing until it is
/// used (IMP-MEM-004). It is used a chunk at a time, and knows which chunks
/// have been: the others are still all zeroes and need not be read to know
/// it. Getting memory from the host is in memory_<host>.cpp, one
/// implementation per host; the rest is in memory.cpp.
///
/// commit() and committed() may be called from several threads at once, as
/// the harts of a machine do (IMP-THR-006). clear() may not.
class Memory {
public:
    /// What commit() makes usable at a time.
    static constexpr std::size_t chunk_size = std::size_t{1} << 20;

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
    void commit(std::size_t offset, std::size_t length) {
        if (length == 0) {
            return;
        }
        const std::size_t last = (offset + length - 1) / chunk_size;
        for (std::size_t chunk = offset / chunk_size; chunk <= last; ++chunk) {
            if (!committed_[chunk].load(std::memory_order_acquire)) [[unlikely]] {
                commit_chunk(chunk);
            }
        }
    }

    /// Whether the chunk that holds `offset` has been committed. One that
    /// has not must not be read, and holds zeroes.
    bool committed(std::size_t offset) const noexcept {
        return committed_[offset / chunk_size].load(std::memory_order_acquire);
    }

    /// Returns the whole block to zeroes and gives its memory back to the host.
    void clear();

private:
    std::size_t chunk_bytes(std::size_t chunk) const noexcept;
    void commit_chunk(std::size_t chunk);

    // One implementation per host.
    static u8* host_reserve(std::size_t size);
    static void host_release(u8* data, std::size_t size) noexcept;
    /// Makes reserved memory readable and writable. It reads as zeroes.
    static void host_commit(u8* data, std::size_t size);
    /// Gives committed memory back, so that it reads as zeroes once
    /// committed again.
    static void host_discard(u8* data, std::size_t size);

    u8* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t chunks_ = 0;
    std::unique_ptr<std::atomic<bool>[]> committed_;
    /// Held while a chunk is committed, so that two threads do not both.
    std::mutex commit_mutex_;
};

} // namespace mym::host
