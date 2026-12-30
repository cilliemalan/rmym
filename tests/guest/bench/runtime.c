/* Runs the workload and reports whether its checksum is the expected one.
 *
 * On mym the report is the exit code, through the power and reset device. The
 * same file compiled for the host prints the checksum instead, which is how
 * `benchmark_expected` is found for a new or changed workload:
 *
 *     cc -O2 -ffp-contract=off runtime.c integer.c -lm && ./a.out
 */
#include "benchmark.h"

#ifdef __riscv

#define POWER ((volatile uint32_t *)0x00100000)
#define POWER_PASS 0x5555u
#define POWER_FAIL 0x3333u

void benchmark_main(void) {
    *POWER = benchmark_run() == benchmark_expected ? POWER_PASS : POWER_FAIL | (1u << 16);
    for (;;) {
    }
}

/* The compiler may call these for the loops it recognises. */
void *memset(void *destination, int byte, size_t length) {
    unsigned char *out = destination;
    while (length-- != 0) {
        *out++ = (unsigned char)byte;
    }
    return destination;
}

void *memcpy(void *destination, const void *source, size_t length) {
    unsigned char *out = destination;
    const unsigned char *in = source;
    while (length-- != 0) {
        *out++ = *in++;
    }
    return destination;
}

#else

#include <stdio.h>

int main(void) {
    const uint64_t checksum = benchmark_run();
    printf("0x%016llx%s\n", (unsigned long long)checksum,
           checksum == benchmark_expected ? "" : "  (differs from benchmark_expected)");
    return 0;
}

#endif
