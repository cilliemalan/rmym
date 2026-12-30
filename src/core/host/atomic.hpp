#pragma once

#include "core/bits.hpp"

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

/// Atomic operations on guest RAM, which is plain host memory rather than
/// std::atomic objects. `address` must be aligned to the operand size.
namespace mym::host {

/// Atomically replaces *address with `desired` if it holds `expected`.
/// Returns whether it did. On failure `expected` receives the value found.
inline bool compare_exchange(u32* address, u32& expected, u32 desired) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    const long found =
        _InterlockedCompareExchange(reinterpret_cast<volatile long*>(address),
                                    static_cast<long>(desired), static_cast<long>(expected));
    const bool swapped = static_cast<u32>(found) == expected;
    expected = static_cast<u32>(found);
    return swapped;
#else
    return __atomic_compare_exchange_n(address, &expected, desired, false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
#endif
}

inline bool compare_exchange(u64* address, u64& expected, u64 desired) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    const __int64 found = _InterlockedCompareExchange64(
        reinterpret_cast<volatile __int64*>(address), static_cast<__int64>(desired),
        static_cast<__int64>(expected));
    const bool swapped = static_cast<u64>(found) == expected;
    expected = static_cast<u64>(found);
    return swapped;
#else
    return __atomic_compare_exchange_n(address, &expected, desired, false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
#endif
}

/// Atomically loads *address.
inline u32 atomic_load(const u32* address) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    // An aligned volatile load is atomic on every Windows host.
    return *reinterpret_cast<const volatile u32*>(address);
#else
    return __atomic_load_n(address, __ATOMIC_SEQ_CST);
#endif
}

inline u64 atomic_load(const u64* address) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    return *reinterpret_cast<const volatile u64*>(address);
#else
    return __atomic_load_n(address, __ATOMIC_SEQ_CST);
#endif
}

/// Stores a pointer that other threads, or code they run, may be reading:
/// they see the old value or the new, never a part of each.
inline void atomic_store(const void** address, const void* value) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    // An aligned volatile store of a pointer is atomic on every Windows host.
    *reinterpret_cast<const void* volatile*>(address) = value;
#else
    __atomic_store_n(address, value, __ATOMIC_RELAXED);
#endif
}

} // namespace mym::host
