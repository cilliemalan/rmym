/* The integer workload (VER-PERF-001): sorting, a bitwise CRC, and division,
 * which between them are mostly branches, shifts, compares and arithmetic on
 * registers, with memory that stays in a small working set. */
#include "benchmark.h"

enum { COUNT = 4096, ROUNDS = 64 };

static uint32_t values[COUNT];

/* Heapsort: data-dependent branches and no recursion. */
static void sift_down(uint32_t *heap, size_t root, size_t end) {
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= end) {
            return;
        }
        if (child + 1 < end && heap[child] < heap[child + 1]) {
            ++child;
        }
        if (heap[root] >= heap[child]) {
            return;
        }
        const uint32_t held = heap[root];
        heap[root] = heap[child];
        heap[child] = held;
        root = child;
    }
}

static void sort(uint32_t *heap, size_t count) {
    for (size_t start = count / 2; start-- != 0;) {
        sift_down(heap, start, count);
    }
    for (size_t end = count; end-- > 1;) {
        const uint32_t held = heap[0];
        heap[0] = heap[end];
        heap[end] = held;
        sift_down(heap, 0, end);
    }
}

static uint32_t crc32(const uint8_t *bytes, size_t length) {
    uint32_t crc = 0xffffffffu;
    for (size_t index = 0; index < length; ++index) {
        crc ^= bytes[index];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
        }
    }
    return ~crc;
}

/* The length of the Collatz sequence from `start`: division and remainder by
 * a value the compiler cannot see. */
static uint64_t collatz(uint64_t start, uint64_t two) {
    uint64_t steps = 0;
    while (start != 1) {
        start = start % two == 0 ? start / two : 3 * start + 1;
        ++steps;
    }
    return steps;
}

uint64_t benchmark_run(void) {
    uint64_t state = 0x9e3779b97f4a7c15u;
    uint64_t checksum = 0;
    volatile uint64_t two = 2;
    for (int round = 0; round < ROUNDS; ++round) {
        for (size_t index = 0; index < COUNT; ++index) {
            values[index] = (uint32_t)random_next(&state);
        }
        checksum += crc32((const uint8_t *)values, sizeof values);
        sort(values, COUNT);
        checksum = checksum * 31 + values[COUNT / 2] + values[round];
        for (uint64_t start = 1; start <= 2000; ++start) {
            checksum += collatz(start + (uint64_t)round, two);
        }
    }
    return checksum;
}

const uint64_t benchmark_expected = 0x6ba205fd66a59bc8u;
