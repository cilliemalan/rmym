/* What a benchmark program provides. Each is one workload that computes a
 * checksum; the checksum must come out as `benchmark_expected`, so that a run
 * which measures a broken machine fails instead of reporting a speed. */
#ifndef MYM_GUEST_BENCHMARK_H
#define MYM_GUEST_BENCHMARK_H

#include <stddef.h>
#include <stdint.h>

uint64_t benchmark_run(void);
extern const uint64_t benchmark_expected;

/* A xorshift generator: fast, and the same on every machine. */
static inline uint64_t random_next(uint64_t* state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

#endif
