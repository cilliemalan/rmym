// Executable memory on POSIX hosts. On macOS it is the platform's JIT memory
// (MAP_JIT), which is writable or executable per thread. On Linux it is an
// anonymous file mapped twice, once executable and once writable, so that no
// mapping is ever both and a write disturbs nobody running the code beside
// it. Where neither is to be had, a page's protection is changed around a
// write.
#include "core/host/executable_memory.hpp"

#include <cstring>
#include <new>

#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

namespace mym::host {

ExecutableMemory::ExecutableMemory(std::size_t size) {
    page_size_ = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    size_ = (size + page_size_ - 1) / page_size_ * page_size_;
#if defined(__APPLE__)
    void* const memory = mmap(nullptr, size_, PROT_READ | PROT_WRITE | PROT_EXEC,
                              MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    writes_beside_running_code_ = true;
#else
    void* memory = MAP_FAILED;
#if defined(__linux__)
    if (const int file = memfd_create("mym-code", MFD_CLOEXEC); file >= 0) {
        if (ftruncate(file, static_cast<off_t>(size_)) == 0) {
            memory = mmap(nullptr, size_, PROT_READ | PROT_EXEC, MAP_SHARED, file, 0);
            if (memory != MAP_FAILED) {
                void* const second =
                    mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
                if (second != MAP_FAILED) {
                    writable_ = static_cast<u8*>(second);
                    writes_beside_running_code_ = true;
                } else {
                    munmap(memory, size_);
                    memory = MAP_FAILED;
                }
            }
        }
        close(file); // the mappings keep the memory
    }
#endif
    if (memory == MAP_FAILED) {
        memory = mmap(nullptr, size_, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
#endif
    if (memory == MAP_FAILED) {
        throw std::bad_alloc();
    }
    data_ = static_cast<u8*>(memory);
}

ExecutableMemory::~ExecutableMemory() {
    munmap(data_, size_);
    if (writable_ != nullptr) {
        munmap(writable_, size_);
    }
}

void ExecutableMemory::write(std::size_t offset, const u8* bytes, std::size_t length) {
    if (length == 0) {
        return;
    }
#if defined(__APPLE__)
    pthread_jit_write_protect_np(0);
    std::memcpy(data_ + offset, bytes, length);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(data_ + offset, length);
#else
    if (writable_ != nullptr) {
        std::memcpy(writable_ + offset, bytes, length);
    } else {
        const std::size_t first = offset / page_size_ * page_size_;
        const std::size_t end = (offset + length + page_size_ - 1) / page_size_ * page_size_;
        if (mprotect(data_ + first, end - first, PROT_READ | PROT_WRITE) != 0) {
            throw std::bad_alloc();
        }
        std::memcpy(data_ + offset, bytes, length);
        if (mprotect(data_ + first, end - first, PROT_READ | PROT_EXEC) != 0) {
            throw std::bad_alloc();
        }
    }
    char* const begin = reinterpret_cast<char*>(data_ + offset);
    __builtin___clear_cache(begin, begin + length);
#endif
}

} // namespace mym::host
