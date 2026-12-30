#pragma once

#include <cmath>

#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
#include <arm64_neon.h>
#endif

/// Fused multiply-add: a * b + c, rounded once in the current rounding mode,
/// raising the host's floating-point exception flags as the host's own
/// instruction does (IMP-JIT-013).
namespace mym::host {

#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)

// Microsoft's library computes fma in software on AArch64 and leaves the
// exception flags wrong, so the instruction is used directly. Every lane holds
// the same operands, so the flags are those of the one operation.
inline float fused_multiply_add(float a, float b, float c) noexcept {
    return vgetq_lane_f32(vfmaq_f32(vdupq_n_f32(c), vdupq_n_f32(a), vdupq_n_f32(b)), 0);
}
inline double fused_multiply_add(double a, double b, double c) noexcept {
    return vgetq_lane_f64(vfmaq_f64(vdupq_n_f64(c), vdupq_n_f64(a), vdupq_n_f64(b)), 0);
}

#else

inline float fused_multiply_add(float a, float b, float c) noexcept {
    return std::fma(a, b, c);
}
inline double fused_multiply_add(double a, double b, double c) noexcept {
    return std::fma(a, b, c);
}

#endif

} // namespace mym::host
