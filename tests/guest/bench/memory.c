/* The memory-heavy workload (VER-PERF-001): a walk along one random cycle
 * through 32 MiB, where almost every load lands on a page the last one did
 * not, and then copies of the whole array, which are the opposite: long runs
 * of loads and stores within a page. */
#include "benchmark.h"

enum { COUNT = 1 << 22, STEPS = 4000000, COPIES = 2 };

static uint32_t next_index[COUNT];
static uint32_t copy[COUNT];

uint64_t benchmark_run(void) {
    /* Sattolo's algorithm: a random permutation that is a single cycle. */
    uint64_t state = 0xd1b54a32d192ed03u;
    for (uint32_t index = 0; index < COUNT; ++index) {
        next_index[index] = index;
    }
    for (uint32_t index = COUNT - 1; index > 0; --index) {
        const uint32_t other = (uint32_t)(random_next(&state) % index);
        const uint32_t held = next_index[index];
        next_index[index] = next_index[other];
        next_index[other] = held;
    }

    uint64_t checksum = 0;
    uint32_t at = 0;
    for (int step = 0; step < STEPS; ++step) {
        at = next_index[at];
        checksum += at;
    }

    for (int pass = 0; pass < COPIES; ++pass) {
        for (uint32_t index = 0; index < COUNT; ++index) {
            copy[index] = next_index[index] + (uint32_t)pass;
        }
        for (uint32_t index = 0; index < COUNT; index += 1021) {
            checksum = checksum * 31 + copy[index];
        }
    }
    return checksum;
}

const uint64_t benchmark_expected = 0xdc341363420dd746u;
