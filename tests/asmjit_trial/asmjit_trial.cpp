// A trial, not part of mym: assembles one function with asmjit, copies it into
// executable memory this file owns, and calls it. See CMakeLists.txt.
//
// No page is ever writable and executable at once, as IMP-JIT-025 will
// require of the JIT.
#include <asmjit/core.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <asmjit/x86.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <asmjit/a64.h>
#else
#error "no asmjit backend for this host"
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

namespace {

using Function = std::uint64_t (*)(std::uint64_t, std::uint64_t);

/// Emits `return a + b` for the host's C calling convention.
bool assemble(asmjit::CodeHolder& code) {
    using asmjit::Error;
#if defined(__x86_64__) || defined(_M_X64)
    namespace x86 = asmjit::x86;
    x86::Assembler assembler(&code);
#if defined(_WIN32)
    const x86::Gp first = x86::rcx;
    const x86::Gp second = x86::rdx;
#else
    const x86::Gp first = x86::rdi;
    const x86::Gp second = x86::rsi;
#endif
    return assembler.lea(x86::rax, x86::ptr(first, second)) == Error::kOk &&
           assembler.ret() == Error::kOk;
#else
    namespace a64 = asmjit::a64;
    a64::Assembler assembler(&code);
    return assembler.add(a64::x0, a64::x0, a64::x1) == Error::kOk &&
           assembler.ret(a64::x30) == Error::kOk;
#endif
}

/// Copies the code into fresh memory and makes it executable. Returns null on
/// failure. The memory is never freed: the process is about to exit.
void* publish(asmjit::CodeHolder& code) {
    using asmjit::Error;
    if (code.flatten() != Error::kOk) {
        return nullptr;
    }
    const std::size_t size = code.code_size();
#if defined(_WIN32)
    void* const memory = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (memory == nullptr) {
        return nullptr;
    }
#elif defined(__APPLE__)
    void* const memory = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                              MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (memory == MAP_FAILED) {
        return nullptr;
    }
    pthread_jit_write_protect_np(0);
#else
    void* const memory =
        mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        return nullptr;
    }
#endif
    // asmjit reports an error if the code shrinks when relocated, which this
    // code cannot.
    const bool copied =
        code.relocate_to_base(reinterpret_cast<std::uintptr_t>(memory)) == Error::kOk &&
        code.copy_flattened_data(memory, size) == Error::kOk;
#if defined(_WIN32)
    DWORD previous = 0;
    if (!copied || VirtualProtect(memory, size, PAGE_EXECUTE_READ, &previous) == 0 ||
        FlushInstructionCache(GetCurrentProcess(), memory, size) == 0) {
        return nullptr;
    }
#elif defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    if (!copied) {
        return nullptr;
    }
    sys_icache_invalidate(memory, size);
#else
    if (!copied || mprotect(memory, size, PROT_READ | PROT_EXEC) != 0) {
        return nullptr;
    }
    char* const begin = static_cast<char*>(memory);
    __builtin___clear_cache(begin, begin + size);
#endif
    return memory;
}

} // namespace

int main() {
    asmjit::CodeHolder code;
    if (code.init(asmjit::Environment::host()) != asmjit::Error::kOk || !assemble(code)) {
        std::fputs("asmjittrial: could not assemble\n", stderr);
        return 1;
    }
    void* const memory = publish(code);
    if (memory == nullptr) {
        std::fputs("asmjittrial: could not publish the code\n", stderr);
        return 1;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): calling generated code
    const auto function = reinterpret_cast<Function>(memory);
    const std::uint64_t result = function(40, 2);
    if (result != 42) {
        std::fprintf(stderr, "asmjittrial: got %llu, wanted 42\n",
                     static_cast<unsigned long long>(result));
        return 1;
    }
    std::puts("asmjittrial: ok");
    return 0;
}
